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
using icts::clustering::AbsorbBuiltChildren;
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
using icts::clustering::DriverChoice;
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

auto expectLegalMaterializedTree(const ClusterSynthInput& input, const icts::ClockBuildResult& result, const ClusterSynthMetrics& metrics) -> void
{
  const RouteEstimator routing(input.route_rc, input.obstructions);
  std::map<const Pin*, const icts::ClockPropagationArc*> arcs;
  std::map<const Pin*, const ClockLoad*> terminals;
  for (const auto& arc : result.output.propagation_arcs) {
    ASSERT_TRUE(arcs.emplace(arc.input_pin, &arc).second);
  }
  for (const auto& load : input.loads) {
    terminals.emplace(load.pin, &load);
  }
  std::map<const Pin*, std::size_t> depths;
  const auto visit = [&](const auto& self, Point<int> origin, const FastStaLibertyCell* driver, icts::EdgeValues slew, std::span<Pin* const> pins,
                         std::size_t depth) -> void {
    EXPECT_LE(pins.size(), depth == 0 ? icts::clustering::EffectiveRootMaxFanout(input) : input.max_fanout);
    std::vector<ClockLoad> loads;
    std::vector<const DriverMaster*> receivers;
    for (const auto* pin : pins) {
      if (const auto terminal = terminals.find(pin); terminal != terminals.end()) {
        loads.push_back(*terminal->second);
        receivers.push_back(nullptr);
        ASSERT_TRUE(depths.emplace(pin, depth).second);
        continue;
      }
      const auto arc = arcs.find(pin);
      ASSERT_NE(arc, arcs.end());
      const auto master
          = std::ranges::find(input.masters, arc->second->inst->get_cell_master(), [](const auto& candidate) { return candidate.liberty.cell_master; });
      ASSERT_NE(master, input.masters.end());
      loads.push_back({.kind = LoadKind::kBuiltBuffer,
                       .access_geom = {.point = pin->get_location()},
                       .pin_cap_pf = master->liberty.input_cap_pf,
                       .slew_limit_ns = master->liberty.input_slew_limit_ns,
                       .receiver_cell = &master->liberty});
      receivers.push_back(&*master);
    }
    const auto route = routing.measure(origin, loads);
    ASSERT_TRUE(route);
    const double cap_limit = depth == 0 ? input.source.cap_limit_pf : std::min(input.max_cap_pf, driver->output_cap_limit_pf);
    EXPECT_LE(std::max(route->physical_load_pf, route->timing_load_pf), cap_limit);
    const auto response = driver ? StageTimingModel::evaluateDriver(*driver, slew, route->timing_load_pf, icts::FastStaAnalysisKind::kLate)
                                 : std::optional<icts::DriverTiming>{{.slew_ns = slew}};
    ASSERT_TRUE(response);
    EXPECT_LE(std::ranges::max(response->worst_slew_ns), input.max_slew_ns);
    for (std::size_t index = 0; index < loads.size(); ++index) {
      const auto& load = loads[index];
      const auto timing = StageTimingModel::evaluateChild(*response, route->elmore_ns[index], load.receiver_cell);
      EXPECT_TRUE(load.acceptsSlew(timing.worst_slew_ns));
      if (receivers[index] != nullptr) {
        const auto* arc = arcs.at(pins[index]);
        self(self, arc->output_pin->get_location(), &receivers[index]->liberty, timing.slew_ns, arc->output_pin->get_net()->get_loads(), depth + 1U);
      }
    }
  };
  visit(visit, input.source.point, input.source.liberty ? &*input.source.liberty : nullptr, input.source.slew_ns, result.output.tree_output.root_input_pins,
        0U);
  ASSERT_EQ(depths.size(), input.loads.size());
  ASSERT_EQ(metrics.depths.size(), input.loads.size());
  for (std::size_t index = 0; index < input.loads.size(); ++index) {
    EXPECT_EQ(depths.at(input.loads[index].pin), metrics.depths[index]);
  }
}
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
TEST(UnifiedCluster, EvaluateDriverStartsBothLaunchEdgesFromTheTriggerEdge)
{
  auto cell = makeMaster().liberty;
  const auto at_slew = [&](double slew) { return StageTimingModel::evaluateDriver(cell, {slew, slew}, 0.05, icts::FastStaAnalysisKind::kLate); };
  const auto rise = at_slew(0.1);
  const auto fall = at_slew(0.3);
  ASSERT_TRUE(rise && fall);
  cell.timing_arc.edge_triggered = true;
  cell.timing_arcs.clear();
  for (const auto& [trigger, expected] : {std::pair{FastStaTransition::kRise, *rise}, {FastStaTransition::kFall, *fall}}) {
    cell.timing_arc.trigger_transition = trigger;
    const auto driver = StageTimingModel::evaluateDriver(cell, {0.1, 0.3}, 0.05, icts::FastStaAnalysisKind::kLate);
    ASSERT_TRUE(driver.has_value());
    EXPECT_EQ(driver->delay_ns, expected.delay_ns);
    EXPECT_EQ(driver->slew_ns, expected.slew_ns);
  }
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
TEST(UnifiedCluster, BottomUpCommitUsesVacanciesAndPreservesShallowTopology)
{
  ClusterFixture fixture({0, 40}, 4U);
  fixture.input.root_ignore_fanout = 3U;
  for (const int x : {20, 30, 40}) {
    fixture.addLoad({x, 40});
  }
  auto fixed = fixture.input.placement;
  fixed.reserved_rects.emplace_back(0, 0, 60, 400);
  fixture.input.occupied_placement = icts::LocalLegalization::prepareCellEnvironment(fixed);
  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_EQ(result.output.inserted_insts.size(), 1U);
  EXPECT_GE(result.output.inserted_insts.front()->get_location().get_x(), 60);
  EXPECT_EQ(metrics.depths, std::vector<std::size_t>(3U, 1U));
  const auto retry = ClusterSynthesizer::build(fixture.input);
  ASSERT_TRUE(retry.summary.success) << retry.summary.failure_reason;
  ASSERT_EQ(retry.output.inserted_insts.size(), 1U);
  EXPECT_EQ(retry.output.inserted_insts.front()->get_location(), result.output.inserted_insts.front()->get_location());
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
  icts::FastStaPiModel pi;
  const auto leg = routing.measure({0, 0}, std::span(loads).first(1U), std::nullopt, &pi);
  ASSERT_TRUE(leg);
  EXPECT_NEAR(pi.near_cap_pf, 0.0505, kTolerance);
  EXPECT_NEAR(pi.far_cap_pf, 0.1005, kTolerance);
  EXPECT_NEAR(pi.resistance_ohm, 20.0, kTolerance);
  const auto wave = icts::FastStaDmpCeff::calcDriverTiming(master.liberty, pi, icts::FastStaTransition::kRise, kSourceSlew);
  ASSERT_TRUE(wave.valid);
  const auto projected = StageTimingModel::projectedDriverSlew(master.liberty, {kSourceSlew, kSourceSlew}, pi, leg->timing_load_pf, nominal_load,
                                                               icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(projected);
  EXPECT_NEAR(projected->front(), wave.driver_slew_ns + 0.20 * (nominal_load - leg->timing_load_pf), kTolerance);
  const auto route = routing.measure({0, 0}, loads, std::nullopt, &pi);
  EXPECT_NEAR(pi.near_cap_pf + pi.far_cap_pf, 0.332, kTolerance);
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
    const double vertical = demand / 40.0 * 14 * 0.001;
    const double coplanar = demand / 50.0 * 18 * 0.002;
    const double physical = 0.20 + 14 * 0.001 + 18 * 0.002 + vertical + coplanar;
    EXPECT_DOUBLE_EQ(route->physical_load_pf, physical);
    EXPECT_DOUBLE_EQ(route->timing_load_pf, physical + coplanar);
    EXPECT_DOUBLE_EQ(route->loadPf(), physical + coplanar);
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
TEST(UnifiedCluster, UnusedRoutingPlaneDoesNotAddViaLandingOrLoad)
{
  auto tech = std::make_shared<icts::ClockWireTechnology>();
  tech->dbu_per_um = 10;
  tech->horizontal_layer = 0;
  tech->vertical_layer = 1;
  tech->layers.resize(3);
  for (std::size_t i = 0; i < tech->layers.size(); ++i) {
    auto& layer = tech->layers[i];
    layer.id = static_cast<int32_t>(i + 1);
    layer.horizontal = i != 1;
    layer.preferred_pitch_dbu = 5;
    layer.width_dbu = 2;
    layer.sheet_resistance_ohm = 1.0;
    layer.area_capacitance_pf_per_um2 = i == 2 ? 0.02 : 0.001;
    layer.edge_capacitance_pf_per_um = i == 2 ? 0.004 : 0.001;
  }
  const icts::ClockWireVia via{.name = {}, .bottom_metal = {{-2, -1, 2, 1}}, .top_metal = {{-1, -1, 1, 1}}};
  tech->vias = {via, via};
  const std::array signals{icts::ClockWireRect{80, 30, 120, 60}};
  const auto map = icts::ClockWireOccupancyMap::build({0, 0, 160, 160}, signals, *tech);
  ASSERT_TRUE(map);
  const auto occupancy = std::make_shared<const icts::ClockWireOccupancyMap>(*map);
  const ClockRouteSegmentRc rc{
      .dbu_per_um = 10, .resistance_per_um_ohm = 5.0, .coupling_layer = icts::DescribeClockWireCoupling(*tech, 0), .metal_width_um = 0.2};
  const RouteEstimator routing(rc, {}, {}, occupancy, tech);
  const ClockLoad load{.kind = LoadKind::kBuiltBuffer, .access_geom = {.point = {50, 40}}, .pin_cap_pf = 0.01};
  const auto route = routing.measure({10, 10}, std::span(&load, 1U));
  ASSERT_TRUE(route);
  if (!route)
    return;
  EXPECT_DOUBLE_EQ(route->loadPf(), std::max(route->physical_load_pf, route->timing_load_pf));
  EXPECT_DOUBLE_EQ(icts::DescribeClockWireCoupling(*tech, 0).sidewall_capacitance_pf_per_um, tech->layers[0].edge_capacitance_pf_per_um);
  auto changed = std::make_shared<icts::ClockWireTechnology>(*tech);
  changed->layers[2].edge_capacitance_pf_per_um *= 2;
  const RouteEstimator other(rc, {}, {}, occupancy, changed);
  const auto unchanged = other.measure({10, 10}, std::span(&load, 1U));
  ASSERT_TRUE(unchanged);
  if (!route || !unchanged)
    return;
  EXPECT_DOUBLE_EQ(unchanged->loadPf(), route->loadPf());
  const std::array compact_loads{load, ClockLoad{.kind = LoadKind::kBuiltBuffer, .access_geom = {.point = {30, 40}}, .pin_cap_pf = 0.01}};
  const auto compact = routing.measure({40, 40}, compact_loads);
  ASSERT_TRUE(compact);
  const auto exterior = routing.measure({10, 10}, compact_loads);
  ASSERT_TRUE(exterior);
  if (!compact || !exterior)
    return;
  EXPECT_GT(exterior->loadPf(), compact->loadPf());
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
    const auto vertical = above * area * tech_layer.area_capacitance_pf_per_um2;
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
  EXPECT_NEAR(safe_cap(*model, "TESTBUF"), cap_limit, kTolerance);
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
TEST(UnifiedCluster, SmallerDriverUsesItsOwnFixedPointForTrunkPlacement)
{
  ClusterFixture fixture({10, 40}, 4U);
  auto& input = fixture.input;
  auto strong = makeMaster();
  strong.liberty.cell_master = "STRONG";
  strong.liberty.area_um2 = 2.0;
  for (auto& table : strong.liberty.timing_arc.slew_tables) {
    for (auto& slew : table.values) {
      slew /= 2.0;
    }
  }
  input.masters.push_back(strong);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const auto weak
      = std::ranges::find_if(timing->masters(), [&](const auto& master) { return master.driver.liberty.cell_master != strong.liberty.cell_master; });
  ASSERT_NE(weak, timing->masters().end());
  const double expected_slew = (0.02 + 0.20 * input.max_cap_pf) / (1.0 - 0.50);
  EXPECT_NEAR(weak->safe_slew_ns, expected_slew, kTolerance);
  EXPECT_NEAR(weak->safe_cap_pf, input.max_cap_pf, kTolerance);
  EXPECT_GT(weak->safe_slew_ns, timing->robustSlewLimit());

  fixture.addLoad({30, 40}, {.kind = LoadKind::kBuiltBuffer});
  fixture.addLoad({50, 40}, {.kind = LoadKind::kBuiltBuffer});
  for (auto& load : input.loads) {
    load.pin_cap_pf = input.max_cap_pf / input.loads.size();
  }
  const RouteEstimator routing(input.route_rc, {});
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto choice = placement.selectRobustAt(input.loads, Polarity::kNonInverted, input.source.point);
  ASSERT_TRUE(choice.has_value());
  EXPECT_EQ(choice->master, &*weak);
  const auto driver
      = StageTimingModel::evaluateDriver(weak->driver.liberty, {expected_slew, expected_slew}, choice->route.timing_load_pf, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(driver.has_value());
  EXPECT_NEAR(std::ranges::max(driver->worst_slew_ns), weak->safe_slew_ns, kTolerance);
  EXPECT_NEAR(choice->load.arrival_max_ns, std::ranges::max(driver->delay_ns), kTolerance);
}
TEST(UnifiedCluster, CalculatesTheFixedPointAcrossCrossingLibertyArcs)
{
  auto master = makeMaster();
  auto first = master.liberty.timing_arc;
  auto second = first;
  const double first_intrinsic = 0.16;
  const double first_slope = 0.10;
  const double second_intrinsic = 0.03;
  const double second_slope = 0.90;
  for (auto [arc, intrinsic, slope] : {std::tuple{&first, first_intrinsic, first_slope}, std::tuple{&second, second_intrinsic, second_slope}}) {
    for (auto& table : arc->slew_tables) {
      auto value = table.values.begin();
      for (const double input : table.axes[0].values) {
        value = std::fill_n(value, table.axes[1].values.size(), intrinsic + slope * input);
      }
    }
  }
  master.liberty.timing_arcs = {std::move(first), std::move(second)};
  const auto model = StageTimingModel::calibrate(std::span(&master, 1U), {}, master.liberty.output_cap_limit_pf, master.liberty.output_slew_limit_ns);
  ASSERT_TRUE(model.has_value());
  const auto& calibrated = model->masters().front();
  EXPECT_NEAR(calibrated.safe_slew_ns, std::max(first_intrinsic / (1.0 - first_slope), second_intrinsic / (1.0 - second_slope)), kTolerance);
  EXPECT_NEAR(calibrated.safe_cap_pf, master.liberty.output_cap_limit_pf, kTolerance);
}
TEST(UnifiedCluster, TrunkRouteCapAppliesToEveryRepeaterFallback)
{
  using icts::clustering::SingleLoadFallback;
  ClusterFixture fixture({10, 40}, 4U);
  auto& input = fixture.input;
  fixture.addLoad({250, 40}, {.kind = LoadKind::kBuiltBuffer});
  fixture.addLoad({10, 40}, {.kind = LoadKind::kBuiltBuffer});
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = input.route_rc.dbu_per_um;
  technology.layers.resize(1);
  technology.layers.front().horizontal = true;
  technology.layers.front().preferred_pitch_dbu = 2;
  technology.layers.front().edge_capacitance_pf_per_um = 0.003;
  input.route_rc.coupling_layer = icts::DescribeClockWireCoupling(technology, 0);
  input.route_rc.metal_width_um = 1.0;
  const std::array signals{icts::ClockWireRect{390, 390, 400, 400}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 400, 400}, signals, technology);
  ASSERT_TRUE(occupancy.has_value());
  const RouteEstimator routing(input.route_rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto& master = timing->masters().front();
  const auto& far = input.loads.front();
  for (const auto loads : {std::span<const ClockLoad>{&far, 1U}, std::span<const ClockLoad>{input.loads}}) {
    const auto route = routing.measure(input.source.point, loads);
    ASSERT_TRUE(route.has_value());
    EXPECT_LT(std::max(route->physical_load_pf, route->timing_load_pf), master.safe_cap_pf);
    EXPECT_LE(route->loadPf(), master.hard_cap_pf);
    EXPECT_TRUE(placement.selectAt(loads, Polarity::kNonInverted, input.source.point));
  }
  for (const auto fallback : {SingleLoadFallback::kDisallow, SingleLoadFallback::kAllowTrunkWireSlew, SingleLoadFallback::kAllow}) {
    EXPECT_TRUE(placement.selectRepeaterAt(far, input.source.point, master.driver.liberty.input_cap_pf, fallback));
    auto overloaded = far;
    overloaded.pin_cap_pf = master.hard_cap_pf;
    EXPECT_FALSE(placement.selectRepeaterAt(overloaded, input.source.point, master.driver.liberty.input_cap_pf, fallback));
  }
  const double distance_um = ManhattanDbu(input.source.point, far.access_geom.point) / input.route_rc.dbu_per_um;
  const auto reach = icts::clustering::RepeaterReachUm(*timing, routing, input.max_slew_ns, distance_um);
  EXPECT_GT(reach, 0.0);
  EXPECT_DOUBLE_EQ(reach, distance_um);
  auto near = far;
  near.access_geom.point = {50, 40};
  const auto safe = placement.selectRepeaterAt(near, input.source.point, master.driver.liberty.input_cap_pf);
  ASSERT_TRUE(safe.has_value());
  if (!safe)
    return;
  EXPECT_LE(safe->route.loadPf(), master.hard_cap_pf);
}
TEST(UnifiedCluster, ReanchoringALongTrunkReducesProjectedRoutedLoad)
{
  ClusterFixture fixture({10, 40}, 4U);
  auto& input = fixture.input;
  fixture.addLoad({260, 40}, {.kind = LoadKind::kBuiltBuffer});
  fixture.addLoad({270, 40}, {.kind = LoadKind::kBuiltBuffer});
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = input.route_rc.dbu_per_um;
  technology.layers.resize(1);
  auto& layer = technology.layers.front();
  layer.horizontal = true;
  layer.preferred_pitch_dbu = 2;
  layer.edge_capacitance_pf_per_um = 0.002;
  input.route_rc.coupling_layer = icts::DescribeClockWireCoupling(technology, 0);
  input.route_rc.metal_width_um = 1.0;
  const std::array signals{icts::ClockWireRect{390, 390, 400, 400}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 400, 400}, signals, technology);
  ASSERT_TRUE(occupancy.has_value());
  const RouteEstimator routing(input.route_rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns, {}, DriverPlacement::TrunkAnchors::kSourceFacing);
  const auto choice = placement.selectAt(input.loads, Polarity::kNonInverted, {140, 40});
  const auto near_loads = placement.selectAt(input.loads, Polarity::kNonInverted, {245, 40});
  ASSERT_TRUE(choice.has_value());
  if (!choice)
    return;
  const auto limits = choice->master->hard_cap_pf;
  EXPECT_LE(choice->route.loadPf(), limits);
  ASSERT_TRUE(near_loads.has_value());
  if (!choice || !near_loads)
    return;
  EXPECT_LT(near_loads->route.loadPf(), choice->route.loadPf());
  EXPECT_LE(near_loads->route.loadPf(), limits);
  EXPECT_EQ(choice->load.sink_weight, input.loads[0].sink_weight + input.loads[1].sink_weight);
}

auto transitionLimitedFamily() -> std::vector<DriverMaster>
{
  auto weak = makeMaster();
  auto strong = makeMaster();
  strong.liberty.cell_master = "WIDE";
  strong.liberty.area_um2 = 2.0;
  strong.liberty.input_cap_pf = 0.015;
  for (auto& table : weak.liberty.timing_arc.slew_tables) {
    auto it = table.values.begin();
    for (double slew : table.axes.front().values)
      for (double cap : table.axes.back().values)
        *it++ = 0.02 + 0.1 * slew + 3.0 * cap;
  }
  return {weak, strong};
}
TEST(UnifiedCluster, OperatingLoadUsesMeasuredPhysicalAndTimingCapacitance)
{
  const auto drivers = transitionLimitedFamily();
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  const auto tier = StageTimingModel::calibrateTopology(drivers, rc, 0.2, 0.5);
  const auto opt = StageTimingModel::calibrate(drivers, rc, 0.2, 0.5);
  ASSERT_TRUE(tier && opt);
  if (!tier || !opt)
    return;
  ASSERT_TRUE(tier->hasOperatingLimits());
  ASSERT_EQ(tier->masters().size(), drivers.size());
  const auto& weak = tier->masters().front();
  const auto& strong = tier->masters().back();
  EXPECT_NEAR(weak.safe_slew_ns, 0.5, kTolerance);
  EXPECT_LT(weak.safe_cap_pf, strong.safe_cap_pf);
  EXPECT_DOUBLE_EQ(weak.hard_cap_pf, 0.2);
  EXPECT_DOUBLE_EQ(weak.transition_budget_ns, opt->masters().front().transition_budget_ns);
  EXPECT_DOUBLE_EQ(weak.safe_cap_pf, opt->masters().front().safe_cap_pf);
  icts::NetParasitics net;
  net.physical_load_pf = 0.10;
  net.timing_load_pf = 0.11;
  net.wirelength_um = 40;
  EXPECT_DOUBLE_EQ(net.loadPf(), 0.11);
  const auto cool = StageTimingModel::calibrate(std::span(drivers).last(1), rc, 0.2, 0.5);
  ASSERT_TRUE(cool);
  if (!cool)
    return;
  EXPECT_FALSE(cool->hasOperatingLimits());
}
TEST(UnifiedCluster, NominalChainMeetsElectricalEnvelope)
{
  const auto family = transitionLimitedFamily();
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  const auto tier = StageTimingModel::calibrateTopology(family, rc, 0.2, 0.5);
  ASSERT_TRUE(tier);
  const auto& weak = tier->masters().front();
  const auto& strong = tier->masters().back();
  EXPECT_NEAR(weak.safe_cap_pf, (0.5 - 0.02 - 0.1 * 0.5) / 3.0, kTolerance);
  EXPECT_NEAR(weak.safe_slew_ns, (0.02 + 3.0 * weak.safe_cap_pf) / 0.9, kTolerance);
  EXPECT_DOUBLE_EQ(strong.safe_cap_pf, strong.hard_cap_pf);
  const auto corner = weak.worstOutputSlew(weak.safe_cap_pf);
  ASSERT_TRUE(corner);
  EXPECT_NEAR(std::ranges::max(*corner), weak.operatingLimitNs(false), kTolerance);
  EXPECT_NEAR(weak.operatingLimitNs(false), weak.safe_slew_ns, kTolerance);
}
TEST(UnifiedCluster, LoadedPadsPreferDelayPerAreaWithinElectricalLimits)
{
  auto family = transitionLimitedFamily();
  // The larger cell buys more delay per stage, but less per unit area.
  for (auto& table : family.front().liberty.timing_arc.delay_tables)
    std::ranges::fill(table.values, 0.1);
  for (auto& table : family.back().liberty.timing_arc.delay_tables)
    std::ranges::fill(table.values, 0.15);
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  const auto tier = StageTimingModel::calibrateTopology(family, rc, 0.2, 0.5);
  ASSERT_TRUE(tier);
  const auto pads = icts::BalancingWorkpoints(*tier, rc, rc.capacitance_per_um_pf, 0.5);
  ASSERT_EQ(pads.size(), family.size());
  EXPECT_LT(pads.front().delay_ns, pads.back().delay_ns);
  EXPECT_LT(pads.front().master->driver.liberty.area_um2 / pads.front().delay_ns, pads.back().master->driver.liberty.area_um2 / pads.back().delay_ns);
}
TEST(UnifiedCluster, SnappedBufferTrialsAreBoundedByCellPitchNotDatabaseResolution)
{
  using icts::clustering::BufferedLegStageLimit;
  // When snap uncertainty exceeds half the leg, finer route coordinates
  // cannot create new legal repeater stations.
  for (const double scale : {1.0, 1000.0}) {
    EXPECT_EQ(BufferedLegStageLimit(63 * scale, 1, 4 * scale, 63 * scale, 8 * scale, 20 * scale, 1), 16);
    EXPECT_EQ(BufferedLegStageLimit(3 * scale, 1, 4 * scale, 3 * scale, scale, 20 * scale, 1), 1);
  }
}
TEST(UnifiedCluster, MixedBufferRecoveryNeedsTwoReachableOriginalFrontierPins)
{
  ClusterFixture fixture({0, 40}, 4U);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto candidates = input.max_fanout + 1U;
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  for (unsigned i = 0; i < candidates; ++i) {
    fixture.addLoad({200 + int(i), 40}, {.kind = LoadKind::kBuiltBuffer});
    frontier.push_back(nodes.size());
    nodes.push_back({input.loads.back(), {}});
  }
  const auto reachable = [&] { return icts::clustering::CanRetainMixedRoots(input, routing, nodes, frontier); };
  EXPECT_FALSE(reachable());
  nodes[0].load.access_geom.point = {10, 40};
  EXPECT_FALSE(reachable());
  nodes[1].load.access_geom.point = {20, 40};
  EXPECT_TRUE(reachable());
  input.source.liberty = makeMaster().liberty;
  for (auto& table : input.source.liberty->timing_arc.slew_tables)
    std::ranges::fill(table.values, input.max_slew_ns * 2);
  EXPECT_FALSE(reachable());
}
TEST(UnifiedCluster, TerminalLoadUsesSinglePassEnvelope)
{
  const auto family = transitionLimitedFamily();
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  const auto tier = StageTimingModel::calibrateTopology(family, rc, 0.2, 0.5);
  const auto opt = StageTimingModel::calibrate(family, rc, 0.2, 0.5);
  ASSERT_TRUE(tier && opt);
  const auto& weak = tier->masters().front();
  EXPECT_GE(weak.loadLimitPf(true), weak.loadLimitPf(false));
  EXPECT_GT(weak.wireLimitUm(true), weak.wireLimitUm(false));
  EXPECT_DOUBLE_EQ(weak.loadLimitPf(true), opt->masters().front().loadLimitPf(true));
  const auto sample = weak.worstOutputSlew(weak.loadLimitPf(true));
  ASSERT_TRUE(sample);
  EXPECT_NEAR(std::ranges::max(*sample), weak.slewLimitNs(true), kTolerance);
}
TEST(UnifiedCluster, OperatingTargetDoesNotRedefineTheElectricalCeiling)
{
  auto family = std::array{makeMaster()};
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  const double target = 0.08;
  auto& driver = family.front();
  driver.input_limits.slew_ns = {target, target};
  driver.output_limits.slew_ns = {target, target};
  const auto tier = StageTimingModel::calibrateTopology(family, rc, 0.2, target, 0.5);
  const auto opt = StageTimingModel::calibrate(family, rc, 0.2, target, 0.5);
  ASSERT_TRUE(tier && opt);
  if (!tier || !opt)
    return;
  EXPECT_FALSE(tier->hasOperatingLimits());
  EXPECT_FALSE(opt->hasOperatingLimits());
  EXPECT_LT(tier->masters().front().safe_cap_pf, 0.2);
  EXPECT_LE(tier->masters().front().safe_slew_ns, target);
  EXPECT_DOUBLE_EQ(tier->masters().front().safe_cap_pf, opt->masters().front().safe_cap_pf);
  const auto limited = StageTimingModel::calibrate(family, rc, 0.2, target, target);
  ASSERT_TRUE(limited);
  if (!limited)
    return;
  EXPECT_TRUE(limited->hasOperatingLimits());
}
TEST(UnifiedCluster, OperatingLeafUpsizesBeforeSplittingLongLoads)
{
  ClusterFixture fixture({20, 40}, 8U, 1400);
  auto& input = fixture.input;
  input.masters = transitionLimitedFamily();
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  const auto tier = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(tier);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*tier, routing, input.placement, input.source.point, input.max_slew_ns);
  for (int x : {100, 500})
    fixture.addLoad({x, 40}, {.kind = LoadKind::kSinkFF});
  auto choice = placement.selectRobustAt(input.loads, input.source.polarity, {100, 40});
  ASSERT_TRUE(choice);
  EXPECT_EQ(choice->master->driver.liberty.cell_master, "TESTBUF");
  AssignmentWork work;
  const auto groups = [&]() { return AssignClockLoads(input.loads, routing, tier->masters().back(), input.max_fanout, 1U, work); };
  EXPECT_EQ(groups().size(), 1U);
  // The fixed receiver already includes its row distance. The old
  // double-escape reserve would have split this legal single-stage net.
  input.loads.back().access_geom.point = {990, 40};
  choice = placement.selectRobustAt(input.loads, input.source.polarity, {100, 40});
  ASSERT_TRUE(choice);
  EXPECT_EQ(choice->master->driver.liberty.cell_master, "WIDE");
  EXPECT_EQ(groups().size(), 1U);
  input.loads.back().access_geom.point = {995, 40};
  EXPECT_TRUE(placement.selectRobustAt(input.loads, input.source.polarity, {100, 40}));
  EXPECT_EQ(groups().size(), 1U);
  input.loads.back().access_geom.point = {1020, 40};
  EXPECT_GT(0.02 + 92 * 0.002, input.max_cap_pf);
  EXPECT_FALSE(placement.selectRobustAt(input.loads, input.source.polarity, {100, 40}));
  EXPECT_EQ(groups().size(), 2U);
  input.loads.back().access_geom.point = {120, 40};
  choice = placement.selectRobustAt(input.loads, input.source.polarity, {100, 40});
  ASSERT_TRUE(choice);
  EXPECT_EQ(choice->master->driver.liberty.cell_master, "TESTBUF");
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

const auto run_uc_KeepsCompactDriversAndUpgradesOrSplitsWideMultiLoadClusters = []() -> void {
  ClusterFixture fixture({40, 40}, 4U, 440);
  auto& input = fixture.input;
  fixture.addLoad({40, 40});
  fixture.addLoad({60, 40});
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.005;
  input.masters.front().liberty.output_slew_limit_ns = 0.17;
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
  EXPECT_GT(std::ranges::max(weak_timing->slew_ns), input.masters.front().liberty.output_slew_limit_ns);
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
};

TEST(UnifiedCluster, KeepsCompactDriversAndUpgradesOrSplitsWideMultiLoadClusters)
{
  run_uc_KeepsCompactDriversAndUpgradesOrSplitsWideMultiLoadClusters();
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
TEST(UnifiedCluster, RepairBoundsMatchExactCertificationForSeparatedLeaves)
{
  constexpr unsigned fanout = 4U;
  ClusterFixture fixture({0, 40}, fanout, 1200);
  auto& input = fixture.input;
  input.max_cap_pf = 0.12;
  input.route_rc.capacitance_per_um_pf = 0.01;
  input.route_rc.timing_capacitance_per_um_pf = 0.01;
  for (const int x : {20, 22, 24, 600, 602, 604}) {
    fixture.addLoad({x, 40});
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  for (std::size_t left = 0U; left < 3U; ++left) {
    for (std::size_t right = 3U; right < input.loads.size(); ++right) {
      const std::array pair{input.loads[left], input.loads[right]};
      EXPECT_FALSE(placement.select(pair, Polarity::kNonInverted));
    }
  }
  AssignmentWork work;
  const auto clusters = BuildClusterLevel(input.loads, *timing, routing, placement, {.max_fanout = fanout}, work);
  ASSERT_TRUE(clusters);
  ASSERT_EQ(clusters->size(), 2U);
  for (const auto first : {0U, 3U}) {
    const LoadGroup expected{first, first + 1U, first + 2U};
    const auto cluster = std::ranges::find(*clusters, expected, &icts::clustering::PlacedCluster::members);
    ASSERT_NE(cluster, clusters->end());
    const auto exact = placement.select(std::span(input.loads).subspan(first, 3U), Polarity::kNonInverted);
    ASSERT_TRUE(exact && cluster->driver);
    EXPECT_EQ(cluster->driver->output, exact->output);
    EXPECT_DOUBLE_EQ(cluster->driver->route.wirelength_um, exact->route.wirelength_um);
    EXPECT_DOUBLE_EQ(cluster->driver->load.arrival_max_ns, exact->load.arrival_max_ns);
  }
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
  input.masters.front().liberty.input_slew_limit_ns = 0.08;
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
  const icts::EdgeValues input_slew{hard->master->safe_slew_ns, hard->master->safe_slew_ns};
  const auto hard_response
      = StageTimingModel::evaluateDriver(hard->master->driver.liberty, input_slew, hard->route.timing_load_pf, icts::FastStaAnalysisKind::kLate);
  if (!hard_response) {
    FAIL() << "Expected fallback timing";
  }
  EXPECT_GT(std::ranges::max(hard_response->slew_ns), hard->master->safe_slew_ns);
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

const auto run_uc_PartialAnchorPullsRescueLateCornersAndPreferShorterWire = []() -> void {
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
};

TEST(UnifiedCluster, PartialAnchorPullsRescueLateCornersAndPreferShorterWire)
{
  run_uc_PartialAnchorPullsRescueLateCornersAndPreferShorterWire();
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
  const RouteEstimator routing(input.route_rc, {});
  small.liberty.cell_master = "TESTBUF_SMALL";
  input.masters.front().liberty.area_um2 = 2.0;
  input.masters.push_back(std::move(small));
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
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

TEST(UnifiedCluster, SharedTrunkStaysOnLoadSideOfConfiguredLayerWall)
{
  ClusterFixture fixture({200, 20}, 4U);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = 0.00018;
  input.route_rc.timing_capacitance_per_um_pf = 0.0002;
  const icts::ClockWireRect wall{50, 65, 350, 85};
  input.pin_access_obstructions = {.vertical_blocked = {wall}, .horizontal_blocked = {wall}, .via_blocked = {wall}};
  fixture.addLoad({180, 120}, {.kind = LoadKind::kBuiltBuffer});
  fixture.addLoad({220, 120}, {.kind = LoadKind::kBuiltBuffer});
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const RouteEstimator routing(input.route_rc, input.obstructions, input.pin_access_obstructions);
  const RouteEstimator bypass(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const DriverPlacement unrestricted(*timing, bypass, input.placement, input.source.point, input.max_slew_ns);
  const auto polarity = input.source.polarity;
  EXPECT_EQ(routing.pinAccessDetours(input.source.point, input.loads, icts::PinAccessLoads::kAll), 2U);
  const auto singleton = std::span(input.loads).first(1);
  EXPECT_EQ(routing.pinAccessDetours(input.source.point, singleton, icts::PinAccessLoads::kAll), 1U);
  auto macro_pin = singleton.front();
  macro_pin.kind = LoadKind::kSinkMacro;
  EXPECT_EQ(routing.pinAccessDetours(input.source.point, std::span(&macro_pin, 1U), icts::PinAccessLoads::kAll), 0U);
  EXPECT_TRUE(placement.selectRepeaterAt(input.loads.front(), input.source.point, input.source.cap_limit_pf));
  const auto repeater = placement.selectRobustAt(singleton, polarity, {180, 120});
  ASSERT_TRUE(repeater);
  EXPECT_EQ(repeater->pin_access_detours, 0U);
  if (const auto moved = placement.pullTrunkTowardSource(*repeater, singleton, input.target_skew_ns, 1.0)) {
    EXPECT_EQ(moved->pin_access_detours, 0U);
    EXPECT_FALSE(routing.blocksPinAccessMove(repeater->output, moved->output));
  }

  AssignmentWork work;
  const auto clusters = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, polarity}, work);
  ASSERT_TRUE(clusters);
  ASSERT_EQ(clusters->size(), 1U);
  ASSERT_TRUE(clusters->front().driver);
  EXPECT_EQ(clusters->front().driver->pin_access_detours, 0U);
  const auto merged = placement.selectMerge(input.loads, polarity);
  ASSERT_TRUE(merged);
  EXPECT_EQ(merged->pin_access_detours, 0U);

  const auto driver = placement.selectRobustAt(input.loads, polarity, {200, 120});
  ASSERT_TRUE(driver);
  const auto unguarded_pull = unrestricted.pullTrunkTowardSource(*driver, input.loads, input.target_skew_ns, 1.0);
  ASSERT_TRUE(unguarded_pull);
  EXPECT_GT(routing.pinAccessDetours(unguarded_pull->output, input.loads, icts::PinAccessLoads::kAll), 0U);
  const auto pulled = placement.pullTrunkTowardSource(*driver, input.loads, input.target_skew_ns, 1.0);
  ASSERT_TRUE(pulled);
  EXPECT_EQ(pulled->pin_access_detours, 0U);

  const auto sibling = ClockLoad{.kind = LoadKind::kBuiltBuffer, .access_geom = {.point = input.source.point}, .pin_cap_pf = 0.01, .slew_limit_ns = 0.5};
  const std::vector<ClusterNode> nodes{{input.loads.front(), {}}, {input.loads.back(), {}}, {driver->load, {0U, 1U}, driver}, {sibling, {}}};
  const LoadGroup frontier{2U, 3U};
  const LoadGroup members{0U, 1U};
  // In a single placement step the midpoint is beyond the wall.
  const auto step = driver->output.get_y() - std::midpoint(input.source.point.get_y(), driver->output.get_y());
  const icts::clustering::ClusterHuddler huddler(nodes, frontier, *timing, routing, step);
  ASSERT_GE(huddler.pullBudgetsDbu().front(), step);
  const auto open = huddler.huddleCluster(members, unrestricted, polarity);
  ASSERT_TRUE(open);
  ASSERT_EQ(open->pulled_children.size(), 1U);
  EXPECT_GT(routing.pinAccessDetours(open->pulled_children.front().driver.output, input.loads, icts::PinAccessLoads::kAll), 0U);
  EXPECT_FALSE(huddler.huddleCluster(members, placement, polarity));

  const std::array split_loads{input.loads.front(), sibling};
  const auto split = placement.selectRobustAt(split_loads, polarity, input.source.point);
  ASSERT_TRUE(split);
  EXPECT_EQ(split->pin_access_detours, 1U);
}

TEST(UnifiedCluster, ClusteringCreditsPullOnlyOnTheReachableSideOfTheMacro)
{
  const icts::ClockWireRect wall{80, 0, 120, 200};
  const ClockRouteSegmentRc rc{.dbu_per_um = 100, .capacitance_per_um_pf = 0.02, .timing_capacitance_per_um_pf = 0.02};
  const RouteEstimator open(rc, {}, {.vertical_blocked = {wall}, .horizontal_blocked = {wall}});
  const std::array loads{ClockLoad{.kind = LoadKind::kBuiltBuffer, .access_geom = {.point = {40, 100}}, .pin_cap_pf = 0.01},
                         ClockLoad{.kind = LoadKind::kBuiltBuffer, .access_geom = {.point = {160, 100}}, .pin_cap_pf = 0.01}};
  const icts::MasterTiming capacity{.safe_cap_pf = 0.03, .hard_cap_pf = 0.03, .safe_wirelength_um = 10.0};
  const std::array pull{60.0, 60.0};
  AssignmentWork work;
  EXPECT_EQ(icts::clustering::AssignClockLoads(loads, open, capacity, 4U, 1U, work, pull, nullptr, true).size(), 2U);
  EXPECT_EQ(icts::clustering::AssignClockLoads(loads, RouteEstimator(rc, {}), capacity, 4U, 1U, work, pull).size(), 1U);
  EXPECT_DOUBLE_EQ(open.detourLowerBound(loads.front().access_geom.point, loads.back().access_geom.point), 0.0);
  EXPECT_GT(open.pinAccessDetourLowerBound(loads.front().access_geom.point, loads.back().access_geom.point), 0.0);
  EXPECT_TRUE(open.measure(loads.front().access_geom.point, std::span(loads).last(1)));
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

TEST(UnifiedCluster, CorridorFacesSourceAndPairsEqualDepthNeighbors)
{
  using namespace icts::clustering;
  const Point<int> source{20, 100};
  ClusterFixture fixture(source, 2U, 1000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  std::vector<ClusterNode> nodes;
  for (const int x : {200, 300, 400, 500}) {
    const bool deep = x == 200 || x == 500;
    const double delay = deep ? 1.0 : 0.0;
    fixture.addLoad({x, 100}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = delay, .arrival_max_ns = delay});
    nodes.push_back({.load = input.loads.back(), .children = {}, .height = deep ? 6U : 1U});
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2, 3}, *cache, GeometricTiming::kSpatialCorridor);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  // The source projection stays at the nearest terminal. The two
  // shallow arms merge first despite equal gaps on either side.
  EXPECT_EQ(nodes[roots->front()].driver->output, Point<int>(200, 100));
  bool paired = false;
  LoadGroup visit = *roots;
  for (std::size_t i = 0; i < visit.size(); ++i) {
    const auto& node = nodes[visit[i]];
    visit.insert(visit.end(), node.children.begin(), node.children.end());
    if (node.children.size() != 2U)
      continue;
    auto children = node.children;
    for (auto& id : children) {
      while (nodes[id].origin == TrunkOrigin::kPadding)
        id = nodes[id].children.front();
    }
    std::ranges::sort(children);
    paired |= children == LoadGroup{1U, 2U};
  }
  EXPECT_TRUE(paired);
}

TEST(UnifiedCluster, CorridorSharesLocalTriplesAcrossUnequalMergeHeights)
{
  using namespace icts::clustering;
  const Point<int> source{270, 100};
  ClusterFixture fixture(source, 3U, 1000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  // After each outer pair joins, the remaining pin on its side is
  // closer than the opposite pin. Charging a full height mismatch
  // instead pairs the two inner pins and strands both outer pairs.
  for (const int x : {200, 220, 260, 315, 355, 375})
    fixture.addLoad({x, 100}, {.kind = LoadKind::kExistingClockBranch});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}});
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2, 3, 4, 5}, *cache, GeometricTiming::kSpatialCorridor);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  const auto& root = nodes[roots->front()];
  ASSERT_TRUE(root.driver);
  EXPECT_EQ(root.driver->output, source);
  ASSERT_EQ(root.children.size(), 2U);
  std::vector<LoadGroup> groups;
  for (const auto id : root.children) {
    const auto& hub = nodes[id];
    EXPECT_EQ(hub.origin, TrunkOrigin::kJunction);
    auto& pins = groups.emplace_back(hub.children);
    std::ranges::sort(pins);
  }
  std::ranges::sort(groups);
  EXPECT_EQ(groups, (std::vector<LoadGroup>{{0U, 1U, 2U}, {3U, 4U, 5U}}));
}

TEST(UnifiedCluster, CorridorRechecksReceiverSlewAtOccupiedSite)
{
  using namespace icts::clustering;
  const Point<int> source{20, 100};
  ClusterFixture fixture(source, 3U, 1000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  auto strong = makeMaster();
  strong.liberty.cell_master = "TESTSTRONG";
  strong.liberty.area_um2 *= 2.0;
  for (auto& table : strong.liberty.timing_arc.slew_tables)
    for (auto& value : table.values)
      value *= 0.5;
  input.masters.push_back(strong);
  for (const int x : {100, 120, 140})
    fixture.addLoad({x, 100}, {.kind = LoadKind::kExistingClockBranch});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  const auto nominal = placement.selectRobustAt(input.loads, input.source.polarity, {100, 100});
  ASSERT_TRUE(nominal);
  ASSERT_EQ(nominal->master->driver.liberty.cell_master, "TESTBUF");
  const auto& weak = *nominal->master;
  const auto moved = routing.measure({600, 100}, input.loads, weak.driver.output_layers);
  ASSERT_TRUE(moved);
  if (!moved)
    return;
  ASSERT_LT(moved->loadPf(), weak.hard_cap_pf);
  const auto transition = [&](double cap) {
    const auto slew = weak.safe_slew_ns;
    return StageTimingModel::evaluateDriver(weak.driver.liberty, {slew, slew}, cap, icts::FastStaAnalysisKind::kLate);
  };
  const auto a = transition(nominal->route.timing_load_pf);
  const auto b = transition(moved->timing_load_pf);
  ASSERT_TRUE(a && b);
  ASSERT_LT(a->slew_ns[0], b->slew_ns[0]);
  input.loads.front().slew_limit_ns = std::midpoint(a->slew_ns[0], b->slew_ns[0]);
  const auto check = [&](const std::string& master) {
    std::vector<ClusterNode> nodes;
    for (const auto& load : input.loads)
      nodes.push_back({.load = load, .children = {}});
    const auto cache = MakeRootClosureCache(input, *timing, routing);
    const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2}, *cache, GeometricTiming::kSpatialCorridor);
    ASSERT_TRUE(roots);
    ASSERT_EQ(roots->size(), 1U);
    const auto& root = nodes[roots->front()];
    ASSERT_TRUE(root.driver);
    EXPECT_EQ(root.children.size(), 3U);
    EXPECT_EQ(root.driver->master->driver.liberty.cell_master, master);
  };
  check("TESTBUF");
  auto occupied = input.placement;
  occupied.reserved_rects.emplace_back(0, 0, 600, 1000);
  input.occupied_placement = icts::LocalLegalization::prepareCellEnvironment(occupied);
  check("TESTSTRONG");
}

TEST(UnifiedCluster, CorridorRecoversBlockedPairWithoutDiscardingNeighbor)
{
  using namespace icts::clustering;
  const Point<int> source{1100, 100};
  ClusterFixture fixture(source, 2U, 2000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  for (const int x : {100, 120, 1700, 1720})
    fixture.addLoad({x, 100}, {.kind = LoadKind::kExistingClockBranch});
  // Nearest free output is 91 um away from the first pin. Its
  // two-receiver wire budget is 90 um, the single-arm reach is 95 um.
  auto occupied = input.placement;
  occupied.reserved_rects.emplace_back(0, 0, 1010, 2000);
  input.occupied_placement = icts::LocalLegalization::prepareCellEnvironment(occupied);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto pair = routing.measure({1010, 100}, std::span(input.loads).first(2U), input.masters.front().output_layers);
  ASSERT_TRUE(pair);
  ASSERT_GT(pair->loadPf(), input.max_cap_pf);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}});
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2, 3}, *cache, GeometricTiming::kSpatialCorridor);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  LoadGroup visit = *roots;
  LoadGroup leaves;
  bool intact = false;
  bool relieved = false;
  for (std::size_t i = 0; i < visit.size(); ++i) {
    const auto& node = nodes[visit[i]];
    if (!node.driver) {
      leaves.push_back(visit[i]);
      continue;
    }
    visit.insert(visit.end(), node.children.begin(), node.children.end());
    auto children = node.children;
    // Timing balance can pad one arm without changing the pairing.
    for (auto& id : children) {
      while (nodes[id].origin == TrunkOrigin::kPadding) {
        ASSERT_EQ(nodes[id].children.size(), 1U);
        id = nodes[id].children.front();
      }
    }
    std::ranges::sort(children);
    intact |= children == LoadGroup{2U, 3U};
    if (node.origin == TrunkOrigin::kRepeater && children == LoadGroup{0U}) {
      EXPECT_GE(node.driver->output.get_x(), 1010);
      relieved = true;
    }
    EXPECT_LE(node.driver->route.loadPf(), node.driver->master->hard_cap_pf);
  }
  std::ranges::sort(leaves);
  EXPECT_EQ(leaves, (LoadGroup{0U, 1U, 2U, 3U}));
  EXPECT_TRUE(intact);
  EXPECT_TRUE(relieved);
}

TEST(UnifiedCluster, CorridorSplitsForkOverBudgetAtOccupiedRowSite)
{
  using namespace icts::clustering;
  const Point<int> source{10, 100};
  ClusterFixture fixture(source, 3U, 2000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  for (const int x : {100, 120, 140})
    fixture.addLoad({x, 100}, {.kind = LoadKind::kExistingClockBranch});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  const auto check = [&](std::size_t fanout) {
    const auto cache = MakeRootClosureCache(input, *timing, routing);
    std::vector<ClusterNode> nodes;
    for (const auto& load : input.loads)
      nodes.push_back({.load = load, .children = {}});
    const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2}, *cache, GeometricTiming::kSpatialCorridor);
    ASSERT_TRUE(roots);
    ASSERT_EQ(roots->size(), 1U);
    EXPECT_EQ(nodes[roots->front()].children.size(), fanout);
  };
  check(3U);
  // The unoccupied row starts 88 um from the first pin. Two pin
  // capacitances fit the remaining load budget, three no longer fit.
  auto occupied = input.placement;
  occupied.reserved_rects.emplace_back(0, 0, 980, 2000);
  input.occupied_placement = icts::LocalLegalization::prepareCellEnvironment(occupied);
  const auto shifted = routing.measure({980, 100}, input.loads, input.masters.front().output_layers);
  ASSERT_TRUE(shifted);
  if (!shifted)
    return;
  EXPECT_GT(shifted->loadPf(), input.max_cap_pf);
  check(2U);
}

TEST(UnifiedCluster, CorridorHandsLocalRegionsToSourceFacingSkeleton)
{
  using namespace icts::clustering;
  const Point<int> source{5000, 100};
  ClusterFixture fixture(source, 4U, 10000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  // Four dense islands. Local fanout is inexpensive, but joining the
  // central pair at the lower level would cross the source cut.
  for (int x : {500, 4500, 5500, 9500})
    for (int offset : {-10, 0, 10})
      fixture.addLoad({x + offset, 100}, {.kind = LoadKind::kExistingClockBranch, .downstream_depth = 1U});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  for (const auto& load : input.loads) {
    frontier.push_back(nodes.size());
    nodes.push_back({.load = load, .children = {}});
  }
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, frontier, *cache, GeometricTiming::kSpatialCorridor);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  const auto& top = nodes[roots->front()];
  ASSERT_TRUE(top.driver);
  EXPECT_EQ(top.driver->output, source);
  ASSERT_EQ(top.children.size(), 2U);
  std::vector<LoadGroup> halves, triples;
  const auto collect = [&](auto&& self, std::size_t id) -> LoadGroup {
    if (nodes[id].children.empty())
      return {id};
    LoadGroup pins;
    for (auto c : nodes[id].children) {
      const auto part = self(self, c);
      pins.insert(pins.end(), part.begin(), part.end());
    }
    std::ranges::sort(pins);
    if (nodes[id].children.size() == 3U)
      triples.push_back(pins);
    return pins;
  };
  for (auto arm : top.children)
    halves.push_back(collect(collect, arm));
  std::ranges::sort(halves);
  std::ranges::sort(triples);
  EXPECT_EQ(halves, (std::vector<LoadGroup>{{0, 1, 2, 3, 4, 5}, {6, 7, 8, 9, 10, 11}}));
  EXPECT_EQ(triples, (std::vector<LoadGroup>{{0, 1, 2}, {3, 4, 5}, {6, 7, 8}, {9, 10, 11}}));
}

TEST(UnifiedCluster, CorridorClosesOppositeRegionsNearSource)
{
  using namespace icts::clustering;
  const Point<int> source{4000, 100};
  ClusterFixture fixture(source, 2U, 6000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  for (const int x : {300, 5500})
    fixture.addLoad({x, 100}, {.kind = LoadKind::kExistingClockBranch, .downstream_depth = 1U});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  GeometricTrunkStats stats;
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1}, *cache, GeometricTiming::kSpatialCorridor, &stats);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  const auto& root = nodes[roots->front()];
  ASSERT_TRUE(root.driver);
  ASSERT_EQ(root.children.size(), 2U);
  EXPECT_EQ(root.driver->output, source);
  EXPECT_EQ(stats.feeder_stages, 0U);
  for (auto id : root.children) {
    auto p = source;
    double length = 0.0;
    while (nodes[id].driver) {
      length += icts::ManhattanDbu(p, nodes[id].load.access_geom.point);
      p = nodes[id].driver->output;
      ASSERT_EQ(nodes[id].children.size(), 1U);
      id = nodes[id].children.front();
    }
    length += icts::ManhattanDbu(p, nodes[id].load.access_geom.point);
    EXPECT_EQ(length, icts::ManhattanDbu(source, nodes[id].load.access_geom.point));
  }
}

TEST(UnifiedCluster, CorridorBuildsSeparateSkeletonsForDistinctArrivalBands)
{
  using namespace icts::clustering;
  const Point<int> source{4000, 100};
  ClusterFixture fixture(source, 4U, 8000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  // Each of two arrival bands contains two local triples. The opposite
  // arms cannot share a lower region even though they share a band.
  for (double arrival : {0.0, 2.0})
    for (int x : {400, 7600})
      for (int off : {-10, 0, 10})
        fixture.addLoad({x + off, 100}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival, .downstream_depth = 1U});
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  for (const auto& load : input.loads) {
    frontier.push_back(nodes.size());
    nodes.push_back({.load = load, .children = {}});
  }
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  GeometricTrunkStats stats;
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, frontier, *cache, GeometricTiming::kSpatialCorridor, &stats);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  EXPECT_EQ(stats.arrival_splits, 1U);
  const auto& root = nodes[roots->front()];
  ASSERT_EQ(root.children.size(), 2U);
  std::vector<LoadGroup> bands;
  for (auto arm : root.children) {
    LoadGroup visit{arm};
    auto& pins = bands.emplace_back();
    std::size_t triples = 0;
    while (!visit.empty()) {
      auto id = visit.back();
      visit.pop_back();
      const auto& children = nodes[id].children;
      if (children.empty())
        pins.push_back(id);
      if (children.size() == 3U)
        ++triples;
      visit.insert(visit.end(), children.begin(), children.end());
    }
    EXPECT_EQ(triples, 2U);
    std::ranges::sort(pins);
  }
  std::ranges::sort(bands);
  EXPECT_EQ(bands, (std::vector<LoadGroup>{{0, 1, 2, 3, 4, 5}, {6, 7, 8, 9, 10, 11}}));
}

TEST(UnifiedCluster, CorridorIndexesOnlyMinimumWireRegion)
{
  using namespace icts::clustering;
  const Point<int> source{10, 100};
  ClusterFixture fixture(source, 2U, 1000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  for (const int x : {100, 175, 235, 255, 280})
    fixture.addLoad({x, 100}, {.kind = LoadKind::kExistingClockBranch});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  input.target_skew_ns = static_cast<double>(std::bit_width(input.loads.size() - 1U)) * timing->stageDelay();
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2, 3, 4}, *cache, GeometricTiming::kSpatialCorridor);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  const auto& top = nodes[roots->front()];
  ASSERT_EQ(top.children.size(), 2U);
  // [235,255] joined to 280 has locus [255,280]. Pin 175 is
  // closer to 100 (75) than to this subtree (80). Extending the
  // locus to 235 would incorrectly price the latter distance at 60.
  std::vector<LoadGroup> partitions;
  for (auto child : top.children) {
    auto& pins = partitions.emplace_back();
    LoadGroup pending{child};
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      if (nodes[id].children.empty())
        pins.push_back(id);
      else
        pending.insert(pending.end(), nodes[id].children.begin(), nodes[id].children.end());
    }
    std::ranges::sort(pins);
  }
  std::ranges::sort(partitions);
  EXPECT_EQ(partitions, (std::vector<LoadGroup>{{0U, 1U}, {2U, 3U, 4U}}));
  ASSERT_TRUE(top.driver);
  EXPECT_EQ(top.driver->output, Point<int>(175, 100));
}

TEST(UnifiedCluster, CorridorSeparatesWideArrivalBandsBeforeSpatialMerging)
{
  using namespace icts::clustering;
  const Point<int> source{2000, 100};
  ClusterFixture fixture(source, 4U, 4000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  // Each arrival band straddles both sides of the source. The local
  // triples fit a driver, but even a pair across the gap cannot.
  for (const int x : {400, 3500, 410, 3510, 420, 3520}) {
    const double arrival = static_cast<double>(input.loads.size() / 2U);
    fixture.addLoad({x, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival});
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  GeometricTrunkStats stats;
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2, 3, 4, 5}, *cache, GeometricTiming::kSpatialCorridor, &stats);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  EXPECT_EQ(stats.arrival_splits, 2U);
  EXPECT_DOUBLE_EQ(stats.max_split_spread_ns, 2.0);
  // Every separated queue must close on both sides before meeting
  // another queue. Check actual descendants, including padded arms.
  std::vector<LoadGroup> pairs;
  const auto collect = [&](auto&& self, std::size_t id) -> LoadGroup {
    if (nodes[id].children.empty())
      return {id};
    LoadGroup leaves;
    for (const auto child : nodes[id].children) {
      auto pins = self(self, child);
      leaves.insert(leaves.end(), pins.begin(), pins.end());
    }
    std::ranges::sort(leaves);
    if (nodes[id].children.size() == 2U && leaves.size() == 2U)
      pairs.push_back(leaves);
    return leaves;
  };
  EXPECT_EQ(collect(collect, roots->front()), (LoadGroup{0U, 1U, 2U, 3U, 4U, 5U}));
  std::ranges::sort(pairs);
  EXPECT_EQ(pairs, (std::vector<LoadGroup>{{0U, 1U}, {2U, 3U}, {4U, 5U}}));
}

TEST(UnifiedCluster, CorridorMergesSpatialNeighborsBeforeInsertingRepeaters)
{
  using namespace icts::clustering;
  const Point<int> source{2000, 100};
  ClusterFixture fixture(source, 4U, 4000);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  // Within one resolvable band local triples fit a single driver,
  // but even a pair across the gap cannot.
  for (const int x : {400, 3500, 410, 3510, 420, 3520}) {
    const double arrival = static_cast<double>(input.loads.size() / 2U) * timing->stageDelay();
    fixture.addLoad({x, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival});
  }
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  GeometricTrunkStats stats;
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1, 2, 3, 4, 5}, *cache, GeometricTiming::kSpatialCorridor, &stats);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  EXPECT_EQ(stats.arrival_splits, 0U);
  LoadGroup visit = *roots;
  std::vector<LoadGroup> clusters;
  std::size_t repeaters = 0;
  for (std::size_t index = 0; index < visit.size(); ++index) {
    const auto& node = nodes[visit[index]];
    if (!node.driver)
      continue;
    visit.insert(visit.end(), node.children.begin(), node.children.end());
    if (node.origin == TrunkOrigin::kRepeater) {
      ++repeaters;
      EXPECT_EQ(node.children.size(), 1U);
    }
    if (node.children.size() == 3U) {
      EXPECT_EQ(node.origin, TrunkOrigin::kJunction);
      auto& children = clusters.emplace_back(node.children);
      for (auto& child : children) {
        while (nodes[child].origin == TrunkOrigin::kPadding) {
          ASSERT_EQ(nodes[child].children.size(), 1U);
          child = nodes[child].children.front();
        }
      }
      std::ranges::sort(children);
    }
  }
  std::ranges::sort(clusters);
  EXPECT_EQ(clusters, (std::vector<LoadGroup>{{0, 2, 4}, {1, 3, 5}}));
  EXPECT_GT(repeaters, 0U);
}

TEST(UnifiedCluster, GeometricMergeStagesAnEarlyArmWithinTheLateArmsDepth)
{
  const Point<int> source{100, 1000};
  ClusterFixture fixture(source, 4U);
  auto& input = fixture.input;
  input.target_skew_ns = 0.01;
  fixture.addLoad({1000, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.0, .arrival_max_ns = 0.0});
  fixture.addLoad({2000, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.4, .arrival_max_ns = 0.4});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  const std::vector<ClusterNode> input_nodes{{.load = input.loads[0], .children = {}, .height = 1U}, {.load = input.loads[1], .children = {}, .height = 4U}};
  auto shortest_nodes = input_nodes;
  const auto shortest_cache = icts::clustering::MakeRootClosureCache(input, *timing, routing);
  const auto shortest = icts::clustering::BuildGeometricTrunk(input, routing, placement, *timing, shortest_nodes, {0U, 1U}, *shortest_cache,
                                                              icts::clustering::GeometricTiming::kShortestRoute);
  ASSERT_TRUE(shortest);
  const auto& unbalanced = shortest_nodes[shortest->front()];
  auto nodes = input_nodes;
  const auto cache = icts::clustering::MakeRootClosureCache(input, *timing, routing);
  const auto roots = icts::clustering::BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0U, 1U}, *cache);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  const auto& root = nodes[roots->front()];
  EXPECT_EQ(root.height, unbalanced.height);
  EXPECT_LE(root.load.arrival_max_ns, 1.05 * unbalanced.load.arrival_max_ns);
  EXPECT_LT(root.load.arrival_max_ns - root.load.arrival_min_ns, 0.90 * (unbalanced.load.arrival_max_ns - unbalanced.load.arrival_min_ns));
  EXPECT_GT(nodes.size(), 3U);
  EXPECT_LE(nodes.size(), 6U);
  EXPECT_EQ(static_cast<std::size_t>(std::ranges::count(nodes, icts::clustering::TrunkOrigin::kPadding, &ClusterNode::origin)), nodes.size() - 3U);
}

TEST(UnifiedCluster, ProjectedEntranceKeepsArrivalCohortsAndRollsBackBetweenTrials)
{
  using namespace icts::clustering;
  const Point<int> source{100, 1000};
  ClusterFixture fixture(source, 4U);
  auto& input = fixture.input;
  input.target_skew_ns = 0.01;
  fixture.addLoad({1000, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.0, .arrival_max_ns = 0.0});
  fixture.addLoad({2000, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.4, .arrival_max_ns = 0.4});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}, .height = 1U}, {.load = input.loads[1], .children = {}, .height = 4U}};
  const auto prefix = nodes.size();
  std::optional<double> projected_latest;
  for (const auto mode : {GeometricTiming::kProjectedCohorts, GeometricTiming::kArrivalBalanced, GeometricTiming::kProjectedCohorts}) {
    const auto cache = MakeRootClosureCache(input, *timing, routing);
    GeometricTrunkStats stats;
    const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0U, 1U}, *cache, mode, &stats);
    ASSERT_TRUE(roots);
    ASSERT_EQ(roots->size(), 1U);
    EXPECT_TRUE(stats.source_facing);
    EXPECT_EQ(stats.arrival_splits, 1U);
    if (mode == GeometricTiming::kProjectedCohorts) {
      const auto latest = nodes[roots->front()].load.arrival_max_ns;
      if (projected_latest) {
        EXPECT_DOUBLE_EQ(latest, *projected_latest);
      }
      projected_latest = latest;
    }
    nodes.resize(prefix);
  }
}

TEST(UnifiedCluster, FlatRegionsSeparateByBufferedSourceFlight)
{
  using namespace icts::clustering;
  const Point<int> source{100, 100};
  ClusterFixture fixture(source, 4U, 20000);
  auto& input = fixture.input;
  input.source.preserved_cell = true;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  for (int x : {300, 16000})
    for (int y : {300, 3500})
      for (int dx : {-10, 0, 10})
        fixture.addLoad({x + dx, y});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  for (const auto& load : input.loads) {
    frontier.push_back(nodes.size());
    nodes.push_back({.load = load, .children = {}});
  }
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  GeometricTrunkStats stats;
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, frontier, *cache, GeometricTiming::kSpatialCorridor, &stats);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  EXPECT_GT(stats.arrival_splits, 0U);
  EXPECT_GT(stats.max_split_spread_ns, 0.0);
  EXPECT_LE(stats.final_depth, stats.depth_cap);
}

TEST(UnifiedCluster, SharedBudgetPricesLoadedPadsEvenWithSparePathDepth)
{
  using namespace icts::clustering;
  // One shared prefix needs two stages. Its two child arms need one
  // stage each. Extra depth on either child cannot buy another slot.
  const std::array demand{ArmDemand{1.2, 0.8}, ArmDemand{0.4, 0.4}, ArmDemand{0.4, 0.4}};
  const auto plan = AllocateSharedPads(demand, 0.4, 4U);
  EXPECT_EQ(plan.slots, 4U);
  EXPECT_DOUBLE_EQ(plan.uncovered_ns, 0.0);
  EXPECT_NEAR(plan.rate(4U, 1.2, 120U), 0.4, kClosureTolerance);
  EXPECT_NEAR(plan.rate(4U, 1.2, 2U), 0.6, kClosureTolerance);
  const auto limited = AllocateSharedPads(demand, 0.4, 3U);
  EXPECT_EQ(limited.slots, 2U);
  EXPECT_NEAR(limited.uncovered_ns, 0.4, kClosureTolerance);
}

TEST(UnifiedCluster, RadialSplitMustPayForTheWholeSourceConnection)
{
  using namespace icts::clustering;
  ClusterSynthMetrics whole;
  whole.arrival_max_ns = 2.0;
  whole.routed_wirelength_um = 800.0;
  whole.max_path_depth = 12U;
  auto split = whole;
  split.arrival_max_ns = 1.0;
  split.routed_wirelength_um -= 50.0;
  split.max_path_depth -= 1U;
  GeometricTrunkStats baseline;
  baseline.feeder_stages = 5U;
  auto candidate = baseline;
  EXPECT_TRUE(KeepSourceFlight(split, candidate, whole, baseline, 0.1));
  // Two more feeder stages consume a local saving of one stage.
  candidate.feeder_stages += 2U;
  EXPECT_FALSE(KeepSourceFlight(split, candidate, whole, baseline, 0.1));
  candidate.feeder_stages = baseline.feeder_stages;
  split.max_path_depth = whole.max_path_depth + 1U;
  EXPECT_FALSE(KeepSourceFlight(split, candidate, whole, baseline, 0.1));
  split.max_path_depth = whole.max_path_depth;
  split.routed_wirelength_um = whole.routed_wirelength_um + 50.0;
  EXPECT_FALSE(KeepSourceFlight(split, candidate, whole, baseline, 0.1));
  whole.buffer_area_um2 = 20.0;
  split.buffer_area_um2 = 22.0;
  EXPECT_TRUE(KeepSourceFlight(split, candidate, whole, baseline, 0.1));
  split.buffer_area_um2 = 44.0;
  EXPECT_FALSE(KeepSourceFlight(split, candidate, whole, baseline, 0.1));
  baseline.inserted_pads = baseline.pad_budget = 1U;
  split.arrival_max_ns = 0.08;
  EXPECT_TRUE(KeepSourceFlight(split, candidate, whole, baseline, 0.1));
}

TEST(UnifiedCluster, CompactPadUsesAvailableStraightLeg)
{
  using namespace icts::clustering;
  const Point<int> source{10000, 10000};
  ClusterFixture fixture(source, 4U, 20000);
  auto& input = fixture.input;
  input.source.preserved_cell = true;
  input.source.feeds_parent_region = true;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.001;
  input.target_skew_ns = 0.01;
  fixture.addLoad({9700, 10000});
  fixture.addLoad({10300, 10000}, {.arrival_min_ns = 0.24, .arrival_max_ns = 0.24, .downstream_depth = 8U});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}, .height = load.downstream_depth});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  GeometricTrunkStats stats;
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1}, *cache, GeometricTiming::kSpatialCorridor, &stats);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  EXPECT_GT(stats.inserted_pads, 0U);
  EXPECT_LT(stats.final_skew_ns, stats.initial_skew_ns);
  EXPECT_LE(stats.final_depth, stats.depth_cap);
  for (const auto& node : nodes)
    if (node.origin == TrunkOrigin::kPadding) {
      ASSERT_TRUE(node.driver);
      EXPECT_EQ(node.driver->output.get_y(), source.get_y());
    }
}

TEST(UnifiedCluster, EarliestBandPrecedesHeavyArmAtSharedFork)
{
  using namespace icts::clustering;
  const Point<int> source{10000, 10000};
  ClusterFixture fixture(source, 4U, 20000);
  auto& input = fixture.input;
  input.masters = transitionLimitedFamily();
  input.source.preserved_cell = true;
  input.source.feeds_parent_region = true;
  input.target_skew_ns = 0.01;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.001;
  fixture.addLoad({9900, 10000});
  fixture.addLoad({10100, 10000}, {.arrival_min_ns = 0.45, .arrival_max_ns = 0.45, .sink_weight = 32U});
  fixture.addLoad({10000, 10200}, {.arrival_min_ns = 0.9, .arrival_max_ns = 0.9, .downstream_depth = 6U});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing && timing->hasOperatingLimits());
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  auto hub = placement.selectRobustAt(input.loads, input.source.polarity, source);
  ASSERT_TRUE(hub);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}, .height = load.downstream_depth});
  const auto first = nodes.size();
  nodes.push_back({hub->load, {0, 1, 2}, *hub, 7U});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  GeometricTrunkStats stats;
  stats.pad_budget = 1U;
  ASSERT_TRUE(BalanceGeometricTrunk(input, routing, placement, *timing, nodes, first, {first}, first, *cache, stats));
  EXPECT_EQ(stats.first_padded_endpoints, 1U);
  EXPECT_NE(nodes[first].children.front(), 0U);
  EXPECT_LT(stats.final_skew_ns, stats.initial_skew_ns);
  EXPECT_LE(stats.inserted_pads, stats.pad_budget);
  EXPECT_LE(stats.final_depth, stats.depth_cap);
}

TEST(UnifiedCluster, RepeaterRefinesRejectedFullStepOnLegalRows)
{
  using namespace icts::clustering;
  ClusterFixture fixture({100, 505}, 4U, 2000, 10);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  fixture.addLoad({1500, 505});
  const auto& load = input.loads.front();
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const double reach = RepeaterReachUm(*timing, routing, input.max_slew_ns, 140.0, load);
  const int full = static_cast<int>(std::floor(reach * input.route_rc.dbu_per_um));
  // Both endpoints sit between rows. Snapping a full leg adds wire
  // beyond the limit, even with the last grid point removed.
  ASSERT_FALSE(placement.selectRepeaterAt(load, {1500 - full + 1, 505}, input.max_cap_pf, SingleLoadFallback::kDisallow));
  fixture.addLoad({100, 505});
  std::vector<ClusterNode> nodes;
  for (const auto& endpoint : input.loads)
    nodes.push_back({.load = endpoint, .children = {}});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  const auto roots = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0, 1}, *cache, GeometricTiming::kSpatialCorridor);
  ASSERT_TRUE(roots);
  ASSERT_EQ(roots->size(), 1U);
  const auto hop = std::ranges::find_if(
      nodes, [](const auto& node) { return node.origin == TrunkOrigin::kRepeater && node.children.size() == 1U && node.children.front() == 0U; });
  ASSERT_NE(hop, nodes.end());
  ASSERT_TRUE(hop->driver);
  EXPECT_GT(1500 - hop->driver->output.get_x(), 0.8 * full);
  EXPECT_LE(hop->driver->route.loadPf(), input.max_cap_pf);
  EXPECT_EQ(hop->driver->placement.origin.get_y() % 10, 0);
}

TEST(UnifiedCluster, GeometricBalancePricesDeliveredSlewAcrossTheFrontier)
{
  using namespace icts::clustering;
  const Point<int> source{10, 10};
  ClusterFixture fixture(source, 4U);
  auto& input = fixture.input;
  // Leave the topology unchanged so that the test isolates timing.
  input.target_skew_ns = 1.0;
  fixture.addLoad({80, 30});
  fixture.addLoad({120, 30});
  fixture.addLoad({220, 30});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.push_back({.load = load, .children = {}});
  const auto cache = MakeRootClosureCache(input, *timing, routing);
  const auto first = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0U, 1U}, *cache, GeometricTiming::kShortestRoute);
  ASSERT_TRUE(first);
  ASSERT_EQ(first->size(), 1U);
  const auto shared = first->front();
  const auto reference = nodes[shared].load.lateWindow();
  const auto root_driver = placement.selectRobustAt(std::array{nodes[shared].load, nodes[2].load}, input.source.polarity, {160, 70});
  ASSERT_TRUE(root_driver);
  const auto start = nodes.size();
  nodes.push_back({root_driver->load, {shared, 2U}, *root_driver, 2U});
  const auto stored = nodes.back().load.lateWindow().spread();
  GeometricTrunkStats stats;
  ASSERT_TRUE(BalanceGeometricTrunk(input, routing, placement, *timing, nodes, start, {start}, 2U, *cache, stats));
  EXPECT_EQ(stats.inserted_pads, 0U);
  EXPECT_EQ(stats.feeder_stages, 0U);
  EXPECT_EQ(nodes[shared].load.lateWindow().max_ns, reference.max_ns);
  AssignmentWork work;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, {start}, work);
  ASSERT_TRUE(closed);
  EXPECT_GT(std::abs(stored - closed->metrics.skewNs()), kTolerance);
  EXPECT_NEAR(stats.final_skew_ns, closed->metrics.skewNs(), kTolerance);
}

TEST(UnifiedCluster, GeometricPaddingRequiresADirectedCheckAtRetainedBoundaries)
{
  const Point<int> source{100, 1000};
  ClusterFixture fixture(source, 4U);
  auto& input = fixture.input;
  input.target_skew_ns = 0.01;
  fixture.addLoad({1000, 1000}, {.kind = LoadKind::kExistingClockBranch, .downstream_depth = 1U});
  fixture.addLoad({2000, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.4, .arrival_max_ns = 0.4, .downstream_depth = 4U});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  for (bool linked : {false, true}) {
    input.timed_early_loads = [linked](std::span<const ClockLoad> loads, std::size_t late) {
      EXPECT_EQ(loads.size(), 2U);
      EXPECT_EQ(late, 1U);
      return std::vector<bool>{linked, false};
    };
    std::vector<ClusterNode> nodes;
    for (const auto& load : input.loads) {
      nodes.push_back({.load = load, .children = {}, .height = load.downstream_depth});
    }
    const auto cache = icts::clustering::MakeRootClosureCache(input, *timing, routing);
    icts::clustering::GeometricTrunkStats stats;
    ASSERT_TRUE(icts::clustering::BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0U, 1U}, *cache,
                                                      icts::clustering::GeometricTiming::kArrivalBalanced, &stats));
    EXPECT_EQ(stats.inserted_pads > 0U, linked);
    if (!linked) {
      EXPECT_EQ(stats.edge_attempts, 0U);
      EXPECT_EQ(stats.initial_depth, stats.final_depth);
      EXPECT_DOUBLE_EQ(stats.initial_skew_ns, stats.final_skew_ns);
    }
  }
}

TEST(UnifiedCluster, OneBoundaryWitnessDoesNotExcludeOtherEarlyArms)
{
  using namespace icts::clustering;
  const Point<int> source{100, 1000};
  ClusterFixture fixture(source, 4U);
  auto& input = fixture.input;
  input.target_skew_ns = 0.01;
  fixture.addLoad({1000, 1000});
  fixture.addLoad({1020, 1000});
  fixture.addLoad({2000, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.4, .arrival_max_ns = 0.4, .downstream_depth = 4U});
  fixture.addLoad({2020, 1000}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.35, .arrival_max_ns = 0.35, .downstream_depth = 4U});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  for (bool linked : {false, true}) {
    input.timed_early_loads = [linked](std::span<const ClockLoad>, std::size_t late) {
      EXPECT_EQ(late, 2U);
      // The selected late reference only checks the other boundary.
      // The two loads on the early arm have no direct check to it.
      return std::vector<bool>{false, false, false, linked};
    };
    std::vector<ClusterNode> nodes;
    for (const auto& load : input.loads) {
      nodes.push_back({.load = load, .children = {}, .height = load.downstream_depth});
    }
    const auto cache = MakeRootClosureCache(input, *timing, routing);
    const auto arm = BuildGeometricTrunk(input, routing, placement, *timing, nodes, {0U, 1U}, *cache, GeometricTiming::kShortestRoute);
    ASSERT_TRUE(arm);
    ASSERT_EQ(arm->size(), 1U);
    GeometricTrunkStats stats;
    ASSERT_TRUE(BuildGeometricTrunk(input, routing, placement, *timing, nodes, {arm->front(), 2U, 3U}, *cache, GeometricTiming::kArrivalBalanced, &stats));
    EXPECT_EQ(stats.inserted_pads > 0U, linked);
    EXPECT_EQ(stats.max_padded_endpoints, linked ? 2U : 0U);
  }
}

TEST(UnifiedCluster, GeometricTiersInheritDrivenSourcePricingWithoutReusingCandidates)
{
  for (bool price : {false, true}) {
    icts::clustering::ClosureSelectionState state;
    state.price_driven_source = price;
    for (auto tier : {1U, 2U}) {
      state.best.emplace();
      state.best->metrics.pin_access_crossed_nets = tier;
      state.priced_frontiers = tier;
      const auto incumbent = state.takeTier();
      ASSERT_TRUE(incumbent.best);
      EXPECT_EQ(incumbent.best->metrics.pin_access_crossed_nets, tier);
      EXPECT_EQ(incumbent.price_driven_source, price);
      EXPECT_EQ(state.price_driven_source, price);
      EXPECT_FALSE(state.best);
      EXPECT_EQ(state.priced_frontiers, 0U);
    }
  }
}

TEST(UnifiedCluster, CompactTierChargesDepthAndSkewToTheSameCharacterizedDelay)
{
  ClusterSynthMetrics direct;
  direct.max_path_depth = 12U;
  direct.max_generated_depth = 10U;
  direct.internal_fanouts.resize(15U);
  direct.routed_wirelength_um = 240.0;
  direct.arrival_min_ns = 1.0;
  direct.arrival_max_ns = 2.0;
  auto tier = direct;
  tier.internal_fanouts.resize(12U);
  tier.routed_wirelength_um = 220.0;
  tier.max_path_depth += 2U;
  tier.max_generated_depth += 2U;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.2, 0.0));
  tier.arrival_min_ns -= 0.4;
  tier.arrival_max_ns -= 0.4;
  EXPECT_TRUE(icts::clustering::KeepLowerCostTier(tier, direct, 0.2, 0.0));
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.21, 0.0));
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.0, 0.0));
  ++tier.max_generated_depth;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.2, 0.0));
  --tier.max_generated_depth;
  tier.arrival_min_ns -= 0.01;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.2, 0.0));
  tier.arrival_min_ns += 0.01;
  tier.routed_wirelength_um = direct.routed_wirelength_um;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.2, 0.0));
  tier.routed_wirelength_um -= 1.0;
  tier.internal_fanouts.resize(14U);
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.2, 0.0));
}

TEST(UnifiedCluster, CompactTierSpendsSkewGainOnlyWhenSavingStagesWithoutDepthOrWireGrowth)
{
  ClusterSynthMetrics direct;
  direct.max_generated_depth = direct.max_path_depth = 3U;
  direct.arrival_min_ns = 1.0;
  direct.arrival_max_ns = 2.0;
  direct.routed_wirelength_um = 100.0;
  direct.internal_fanouts.resize(2U);
  auto tier = direct;
  tier.internal_fanouts.pop_back();
  tier.arrival_max_ns += 0.125;
  tier.arrival_min_ns += 0.25;
  EXPECT_TRUE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
  auto worse = tier;
  worse.arrival_min_ns -= 0.01;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(worse, direct, 0.05, 0.0));
  worse = tier;
  worse.max_generated_depth++;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(worse, direct, 0.05, 0.0));
  worse = tier;
  worse.routed_wirelength_um += 1.0;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(worse, direct, 0.05, 0.0));
  tier.internal_fanouts = direct.internal_fanouts;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
}

TEST(UnifiedCluster, ProjectedEntranceCanBeatIncumbentBehindLosingLocalWinner)
{
  using icts::clustering::WinsProjectedHandoff;
  ClusterSynthMetrics direct;
  direct.max_generated_depth = direct.max_path_depth = 5U;
  direct.arrival_min_ns = 2.0;
  direct.arrival_max_ns = 2.5;
  direct.routed_wirelength_um = 100.0;
  direct.internal_fanouts.resize(4U);
  auto local = direct;
  local.internal_fanouts.resize(5U);
  local.arrival_min_ns -= 0.4;
  local.arrival_max_ns -= 0.4;
  auto projected = direct;
  projected.max_generated_depth = projected.max_path_depth = 4U;
  projected.arrival_min_ns -= 0.25;
  projected.arrival_max_ns -= 0.2;
  projected.routed_wirelength_um -= 1.0;
  projected.internal_fanouts.pop_back();
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(projected, local, 0.1, 0.0));
  EXPECT_TRUE(WinsProjectedHandoff(projected, local, &direct, 0.1, 0.0, false, 0U));
  EXPECT_FALSE(WinsProjectedHandoff(projected, local, nullptr, 0.1, 0.0, false, 0U));
  local.internal_fanouts.resize(3U);
  EXPECT_FALSE(WinsProjectedHandoff(projected, local, &direct, 0.1, 0.0, false, 0U));
}

TEST(UnifiedCluster, TierWindowSavingsRequireUnresolvedSkewAndOneStageCover)
{
  using icts::clustering::KeepLowerCostTier;
  ClusterSynthMetrics direct;
  direct.max_generated_depth = direct.max_path_depth = 3U;
  direct.arrival_min_ns = 2.0;
  direct.arrival_max_ns = 3.0;
  direct.routed_wirelength_um = 10.0;
  direct.internal_fanouts.resize(3U);
  auto tier = direct;
  tier.internal_fanouts.pop_back();
  tier.arrival_max_ns -= 0.125;
  tier.arrival_min_ns -= 0.375;
  tier.routed_wirelength_um = 9.0;
  EXPECT_TRUE(KeepLowerCostTier(tier, direct, 0.125, 0.5));
  EXPECT_FALSE(KeepLowerCostTier(tier, direct, 0.0625, 0.5));
  EXPECT_FALSE(KeepLowerCostTier(tier, direct, 0.125, 1.0));
  tier.routed_wirelength_um = 9.875;
  EXPECT_FALSE(KeepLowerCostTier(tier, direct, 0.125, 0.5));
  tier.routed_wirelength_um = 9.0;
  tier.arrival_min_ns = 1.8125;
  EXPECT_FALSE(KeepLowerCostTier(tier, direct, 0.125, 1.0));
  tier.arrival_min_ns = 1.625;
  tier.internal_fanouts = direct.internal_fanouts;
  EXPECT_FALSE(KeepLowerCostTier(tier, direct, 0.125, 0.5));
}

TEST(UnifiedCluster, PaddedLocalWinnerCanYieldToCheaperProjectedEntrance)
{
  using namespace icts::clustering;
  ClusterSynthMetrics direct;
  direct.max_generated_depth = direct.max_path_depth = 5U;
  direct.arrival_max_ns = 3.0;
  direct.arrival_min_ns = 2.0;
  direct.internal_fanouts.resize(4U);
  direct.routed_wirelength_um = 10.0;
  auto local = direct;
  local.max_generated_depth = local.max_path_depth = 3U;
  local.internal_fanouts.pop_back();
  local.routed_wirelength_um = 9.0;
  ASSERT_TRUE(KeepLowerCostTier(local, direct, 0.1, 0.5));
  auto projected = local;
  projected.max_generated_depth = projected.max_path_depth = 4U;
  projected.arrival_min_ns += 0.25;
  projected.arrival_max_ns += 0.25;
  projected.internal_fanouts.pop_back();
  projected.routed_wirelength_um = 8.0;
  EXPECT_TRUE(WinsProjectedHandoff(projected, local, &direct, 0.1, 0.5, true, 0U));
  EXPECT_TRUE(WinsProjectedHandoff(projected, local, nullptr, 0.1, 0.5, true, 4U));
  EXPECT_FALSE(WinsProjectedHandoff(projected, local, nullptr, 0.1, 0.5, true, 3U));
  EXPECT_FALSE(WinsProjectedHandoff(projected, local, &direct, 0.1, 0.5, false, 5U));
  projected.routed_wirelength_um = 8.5;
  EXPECT_FALSE(WinsProjectedHandoff(projected, local, &direct, 0.1, 0.5, true, 5U));
  projected.routed_wirelength_um = 8.0;
  projected.arrival_min_ns -= 0.125;
  EXPECT_FALSE(WinsProjectedHandoff(projected, local, &direct, 0.1, 0.5, true, 5U));
}

TEST(UnifiedCluster, CompactFrontierExtendsItsSingleTierOnlyWithBothSavings)
{
  using icts::clustering::ExtendCompactTierSearch;
  constexpr std::size_t fanout = 4U;
  const auto before = fanout * fanout - 1U;
  unsigned limit = before > fanout * fanout ? 2U : 1U;
  ASSERT_EQ(limit, 1U);
  EXPECT_FALSE(ExtendCompactTierSearch(1U, limit, before - 1U, fanout, false, true));
  EXPECT_FALSE(ExtendCompactTierSearch(1U, limit, before - 1U, fanout, true, false));
  ASSERT_TRUE(ExtendCompactTierSearch(1U, limit, before - 1U, fanout, true, true));
  ++limit;
  EXPECT_FALSE(ExtendCompactTierSearch(1U, limit, before - 1U, fanout, true, true));
  EXPECT_FALSE(ExtendCompactTierSearch(2U, limit, fanout, fanout, true, true));
  EXPECT_FALSE(ExtendCompactTierSearch(2U, limit, 2U * fanout * fanout + 1U, fanout, true, true));
  ASSERT_TRUE(ExtendCompactTierSearch(2U, limit, fanout + 2U, fanout, true, true));
  ++limit;
  EXPECT_FALSE(ExtendCompactTierSearch(3U, limit, fanout + 1U, fanout, true, true));
}

TEST(UnifiedCluster, TierPricesWireDelayDespiteProvisionalDriveArea)
{
  ClusterSynthMetrics direct;
  direct.routed_wirelength_um = 100.0;
  direct.buffer_area_um2 = 20.0;
  direct.max_generated_depth = direct.max_path_depth = 3U;
  direct.arrival_min_ns = 1.0;
  direct.arrival_max_ns = 2.0;
  direct.internal_fanouts.resize(3U);
  auto tier = direct;
  tier.internal_fanouts.pop_back();
  tier.arrival_max_ns += 0.1;
  tier.arrival_min_ns += 0.15;
  tier.routed_wirelength_um = 90.0;
  tier.buffer_area_um2 = 18.0;
  EXPECT_TRUE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
  auto worse = tier;
  worse.buffer_area_um2 = direct.buffer_area_um2 + 1.0;
  EXPECT_TRUE(icts::clustering::KeepLowerCostTier(worse, direct, 0.05, 0.0));
  worse.internal_fanouts = direct.internal_fanouts;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(worse, direct, 0.05, 0.0));
  worse = tier;
  worse.routed_wirelength_um = 99.0;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(worse, direct, 0.05, 0.0));
  worse = tier;
  ++worse.max_generated_depth;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(worse, direct, 0.05, 0.0));
  tier.arrival_min_ns = direct.arrival_min_ns;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
}

TEST(UnifiedCluster, ResidualTierLatencyNeedsStrictWireDelaySavings)
{
  using namespace icts::clustering;
  ClusterSynthMetrics direct;
  direct.arrival_min_ns = 1.0;
  direct.arrival_max_ns = 3.0;
  direct.routed_wirelength_um = 4.0;
  direct.internal_fanouts.resize(2U);
  auto tier = direct;
  tier.internal_fanouts.pop_back();
  tier.arrival_min_ns = 2.5;
  tier.arrival_max_ns = 4.0;
  tier.routed_wirelength_um = 3.0;
  ASSERT_DOUBLE_EQ(tier.routed_wirelength_um * tier.arrival_max_ns, direct.routed_wirelength_um * direct.arrival_max_ns);
  EXPECT_FALSE(KeepLowerCostTier(tier, direct, 0.1, 0.0));
  tier.routed_wirelength_um = 2.5;
  EXPECT_TRUE(KeepLowerCostTier(tier, direct, 0.1, 0.0));
  ++tier.max_path_depth;
  EXPECT_FALSE(KeepLowerCostTier(tier, direct, 0.1, 0.0));
}

TEST(UnifiedCluster, CompactTierDoesNotTradeAwayLatestOrRoutingBudget)
{
  ClusterSynthMetrics direct;
  direct.routed_wirelength_um = 120.0;
  direct.arrival_min_ns = 1.0;
  direct.arrival_max_ns = 1.5;
  direct.buffer_area_um2 = 10.0;
  direct.switching_energy_pj = 1.0;
  auto tier = direct;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
  tier.routed_wirelength_um += 1.0;
  tier.buffer_area_um2 -= 1.0;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
  tier.switching_energy_pj -= 0.01;
  EXPECT_TRUE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
  tier.arrival_min_ns += 0.1;
  tier.arrival_max_ns += 0.01;
  EXPECT_FALSE(icts::clustering::KeepLowerCostTier(tier, direct, 0.05, 0.0));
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

TEST(UnifiedCluster, RepairAndRebalanceAreDeterministicAcrossWorkerCounts)
{
  constexpr unsigned fanout = 8U;
  ClusterFixture fixture({0, 40}, fanout, 1000);
  for (const bool terminal : {false, true}) {
    SCOPED_TRACE(terminal);
    const ClockLoad trunk{.kind = terminal ? LoadKind::kSinkFF : LoadKind::kExistingClockBranch};
    for (int index = 0; index < 513; ++index) {
      fixture.addLoad({200 + (index % 32) * 20, 40 + (index / 32) * 20}, trunk);
    }
    const auto& input = fixture.input;
    const auto original_worker_count = dmInst->get_config().get_thread_number();
    struct WorkerCountRestore
    {
      int value;
      ~WorkerCountRestore() { dmInst->get_config().set_thread_number(value); }
    } restore{original_worker_count};

    const RouteEstimator routing(input.route_rc, input.obstructions);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    ASSERT_TRUE(timing);
    const auto build_level = [&](int workers) {
      dmInst->get_config().set_thread_number(workers);
      const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
      AssignmentWork work;
      return BuildClusterLevel(input.loads, *timing, routing, placement, {.max_fanout = fanout, .upstream_polarity = input.source.polarity}, work);
    };

    const auto serial = build_level(1);
    const auto parallel = build_level(4);
    ASSERT_TRUE(serial.has_value());
    ASSERT_TRUE(parallel.has_value());
    ASSERT_GT(serial->size(), 64U);
    ASSERT_EQ(serial->size(), parallel->size());
    for (std::size_t index = 0; index < serial->size(); ++index) {
      const auto& lhs = serial->at(index);
      const auto& rhs = parallel->at(index);
      EXPECT_EQ(lhs.members, rhs.members);
      ASSERT_EQ(lhs.driver.has_value(), rhs.driver.has_value());
      if (!lhs.driver) {
        continue;
      }
      EXPECT_EQ(lhs.driver->master->driver.liberty.cell_master, rhs.driver->master->driver.liberty.cell_master);
      EXPECT_EQ(lhs.driver->output, rhs.driver->output);
      EXPECT_EQ(std::bit_cast<std::uint64_t>(lhs.driver->route.wirelength_um), std::bit_cast<std::uint64_t>(rhs.driver->route.wirelength_um));
      EXPECT_EQ(std::bit_cast<std::uint64_t>(lhs.driver->load.arrival_max_ns), std::bit_cast<std::uint64_t>(rhs.driver->load.arrival_max_ns));
      EXPECT_EQ(lhs.driver->route.elmore_ns, rhs.driver->route.elmore_ns);
    }
  }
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

TEST(UnifiedCluster, OverTargetClosurePrefersTimingToOneLessStage)
{
  constexpr double target_skew = 0.08;
  icts::clustering::ClosedTree compact;
  compact.roots = {0U};
  compact.metrics.depths = {9U, 10U};
  compact.metrics.arrival_min_ns = 0.70;
  compact.metrics.arrival_max_ns = 1.05;
  compact.metrics.buffer_area_um2 = 10.0;

  auto wide = compact;
  wide.roots = {0U, 1U, 2U, 3U};
  wide.metrics.depths = {6U, 9U};
  wide.metrics.arrival_max_ns += 0.30;
  wide.metrics.buffer_area_um2 = compact.metrics.buffer_area_um2 - 1.0;
  ASSERT_GT(compact.metrics.skewNs(), target_skew);
  ASSERT_GT(wide.metrics.skewNs(), compact.metrics.skewNs());
  EXPECT_TRUE(BetterClosure(compact, wide, target_skew, true));
  EXPECT_FALSE(BetterClosure(wide, compact, target_skew, true));

  compact.metrics.arrival_min_ns = compact.metrics.arrival_max_ns - target_skew / 2.0;
  EXPECT_TRUE(BetterClosure(compact, wide, target_skew, true));
  wide.metrics.arrival_min_ns = wide.metrics.arrival_max_ns - target_skew / 2.0;
  EXPECT_TRUE(BetterClosure(wide, compact, target_skew, true));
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

TEST(UnifiedCluster, KeepsCompactLeafHubsLocalWhenTrunksCanHuddle)
{
  ClusterFixture fixture({380, 380}, 4U, 600);
  auto& input = fixture.input;
  auto leaf = makeMaster(false, 0.045);
  leaf.liberty.cell_master = "LEAF_BUF";
  auto trunk = makeMaster(false, 0.120);
  trunk.liberty.cell_master = "TRUNK_BUF";
  trunk.liberty.input_cap_pf = 0.015;
  trunk.liberty.area_um2 = 2.5;
  input.masters = {leaf, trunk};
  input.source.cap_limit_pf = 0.025;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  for (const Point<int>& corner : {Point<int>{40, 40}, {40, 500}, {500, 40}, {500, 500}}) {
    fixture.addLoad(corner);
    fixture.addLoad({corner.get_x() + 2, corner.get_y()});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  LoadGroup frontier;
  std::vector<ClockLoad> leaf_loads;
  for (std::size_t first = 0U; first < input.loads.size(); first += 2U) {
    auto driver = placement.select(std::span(input.loads).subspan(first, 2U), input.source.polarity);
    ASSERT_TRUE(driver);
    ASSERT_EQ(driver->master->driver.liberty.cell_master, leaf.liberty.cell_master);
    frontier.push_back(nodes.size());
    leaf_loads.push_back(driver->load);
    nodes.push_back({driver->load, {first, first + 1U}, std::move(driver)});
  }
  AssignmentWork work;
  ASSERT_FALSE(placement.select(leaf_loads, input.source.polarity));
  const auto original = BuildClusterLevel(leaf_loads, *timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
  ASSERT_TRUE(original);
  ASSERT_GT(original->size(), 1U);

  TreeLevel leaf_level{.cohorts = {frontier, {}}};
  ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, leaf_level, work));
  ASSERT_GT(leaf_level.clusters.front().size(), 1U);
  for (const auto& cluster : leaf_level.clusters.front()) {
    for (const auto& pulled : cluster.pulled_children) {
      const auto& original = nodes[frontier[pulled.member]];
      const auto& first = nodes[original.children.front()].load.access_geom.point;
      const auto& last = nodes[original.children.back()].load.access_geom.point;
      const auto& p = pulled.driver.output;
      const double sink_span = ManhattanDbu(first, last);
      const double excess_hpwl = (ManhattanDbu(first, p) + ManhattanDbu(last, p) - sink_span) / 2U;
      EXPECT_LE(excess_hpwl, sink_span);
    }
  }
  for (std::size_t i = 0U; i < input.loads.size(); ++i) {
    nodes[i].load.kind = LoadKind::kExistingClockBranch;
  }
  TreeLevel level{.cohorts = {frontier, {}}};
  ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, level, work));
  ASSERT_EQ(level.clusters.front().size(), 1U);
  auto& cluster = level.clusters.front().front();
  ASSERT_TRUE(cluster.driver);
  EXPECT_EQ(cluster.driver->master->driver.liberty.cell_master, trunk.liberty.cell_master);
  EXPECT_EQ(cluster.members.size(), frontier.size());
  ASSERT_FALSE(cluster.pulled_children.empty());
  const auto hub = AppendCluster(nodes, cluster, frontier);
  ASSERT_EQ(nodes[hub].children.size(), frontier.size());
  for (std::size_t i = 0U; i < frontier.size(); ++i) {
    const auto& original_child = nodes[frontier[i]];
    const auto& placed_child = nodes[nodes[hub].children[i]];
    EXPECT_EQ(original_child.load.access_geom.point, leaf_loads[i].access_geom.point);
    EXPECT_EQ(placed_child.children, original_child.children);
    EXPECT_EQ(placed_child.driver->master, original_child.driver->master);
  }
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, {hub}, work);
  ASSERT_TRUE(closed);
  EXPECT_EQ(closed->roots, LoadGroup{hub});
  EXPECT_EQ(closed->metrics.depths, std::vector<std::size_t>(input.loads.size(), 2U));
}

TEST(UnifiedCluster, AbsorbsBuiltTrunksAndPreservesDriversWithRawSinks)
{
  for (const auto raw_kind : {LoadKind::kSinkFF, LoadKind::kSinkMacro}) {
    ClusterFixture fixture({0, 40}, 4U);
    auto& input = fixture.input;
    input.target_skew_ns = 0.08;
    fixture.addLoad({20, 40}, {.kind = raw_kind});
    for (const int x : {24, 28, 32, 36}) {
      const double arrival = x == 24 ? 0.0 : 0.04;
      fixture.addLoad({x, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival});
    }
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    ASSERT_TRUE(timing);
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    std::vector<ClusterNode> nodes;
    for (const auto& load : input.loads) {
      nodes.push_back({load, {}});
    }
    const auto append = [&](LoadGroup children) -> std::size_t {
      std::vector<ClockLoad> loads;
      for (const auto child : children) {
        loads.push_back(nodes[child].load);
      }
      auto driver = placement.select(loads, input.source.polarity);
      if (!driver) {
        ADD_FAILURE() << "Expected a certified driver";
        return nodes.size();
      }
      nodes.push_back({driver->load, std::move(children), std::move(driver)});
      return nodes.size() - 1U;
    };
    const auto leaf = append({0U, 1U});
    ASSERT_LT(leaf, nodes.size());
    const auto first = append({2U, 3U});
    ASSERT_LT(first, nodes.size());
    const auto second = append({4U});
    ASSERT_LT(second, nodes.size());
    const auto paired = append({first, second});
    ASSERT_LT(paired, nodes.size());
    // At zero target skew, a single dissolution raises the remaining late
    // path's cap or widens skew. Removing both restores a balanced level.
    AbsorbBuiltChildren(placement, nodes, paired, input.max_fanout, 0.0);
    EXPECT_EQ(nodes[paired].children, (LoadGroup{2U, 3U, 4U}));

    const auto hub = append({leaf, first, second});
    ASSERT_LT(hub, nodes.size());
    const auto old_arrival = nodes[hub].load.arrival_max_ns;
    const auto old_size = nodes.size();

    AbsorbBuiltChildren(placement, nodes, hub, input.max_fanout, input.target_skew_ns);
    EXPECT_EQ(nodes.size(), old_size);
    EXPECT_EQ(nodes[hub].children, (LoadGroup{leaf, 2U, 3U, 4U}));
    EXPECT_EQ(nodes[leaf].children, (LoadGroup{0U, 1U}));
    EXPECT_EQ(nodes[first].children, (LoadGroup{2U, 3U}));
    EXPECT_EQ(nodes[second].children, LoadGroup{4U});
    EXPECT_LE(nodes[hub].load.arrival_max_ns, old_arrival);
  }
}

TEST(UnifiedCluster, RepeaterReachIncludesTheRequestedEndpointWhenItFits)
{
  const auto master = makeMaster();
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .resistance_per_um_ohm = 2.0, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.001};
  const auto timing = StageTimingModel::calibrate(std::span(&master, 1U), rc, 0.2, 0.5);
  ASSERT_TRUE(timing);
  constexpr double near_um = 10.0;
  constexpr double far_um = 300.0;
  const RouteEstimator routing(rc, {});
  EXPECT_EQ(icts::clustering::RepeaterReachUm(*timing, routing, 0.5, near_um), near_um);
  EXPECT_LT(icts::clustering::RepeaterReachUm(*timing, routing, 0.5, far_um), far_um);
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

TEST(UnifiedCluster, ReleasesDeferredExistingBranchesWhenTheFrontierStalls)
{
  constexpr unsigned fanout = 32U;
  constexpr unsigned existing_count = 33U;
  ClusterFixture fixture({0, 40}, fanout, 1000);
  // Two early ordinary sinks create one built hub at the source. The
  // preserved branches span several stage delays and initially exceed the
  // legal source fanout by one after that hub is formed.
  fixture.addLoad({0, 40});
  fixture.addLoad({1, 40});
  for (unsigned index = 0U; index < existing_count; ++index) {
    const double arrival = 0.30 + 0.30 * static_cast<double>(index) / static_cast<double>(existing_count - 1U);
    fixture.addLoad({100 + 20 * static_cast<int>(index), 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival});
  }

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  EXPECT_EQ(metrics.terminal_count, fixture.input.loads.size());
  EXPECT_LE(result.output.tree_output.root_input_pins.size(), fanout);
  expectLegalMaterializedTree(fixture.input, result, metrics);
}

TEST(UnifiedCluster, ZenoGuardPreservesAnAscentAtTheFanoutFraction)
{
  ClusterFixture fixture({0, 40}, 3U, 6500);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 2.0, .capacitance_per_um_pf = 0.005, .timing_capacitance_per_um_pf = 0.005};
  constexpr auto branch = LoadKind::kExistingClockBranch;
  // The five nearby loads merge into two groups, and the four distant
  // singletons remain. Nine loads become six, exactly one fanout fraction.
  for (const int x : {100, 101, 102, 103, 104}) {
    fixture.addLoad({x, 40}, {.kind = branch});
  }
  for (const int x : {2000, 3000, 4000, 5000}) {
    fixture.addLoad({x, 40}, {.kind = branch});
  }

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_GT(metrics.ascent_rounds, 0U);
  EXPECT_NE(metrics.first_zeno_round, 1U);
  expectLegalMaterializedTree(input, result, metrics);
}

TEST(UnifiedCluster, ZenoGuardAdvancesAllIsolatedSingletonsInLockstepAcrossWorkerCounts)
{
  ClusterFixture fixture({0, 40}, 2U, 12000);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 2.0, .capacitance_per_um_pf = 0.005, .timing_capacitance_per_um_pf = 0.005};
  for (const int x : {100, 120}) {
    fixture.addLoad({x, 40});
    fixture.addLoad({x + 1, 40});
  }
  for (int row = 0; row < 10; ++row) {
    for (int column = 0; column < 8; ++column) {
      fixture.addLoad({1000 + column * 500, 1000 + row * 500});
    }
  }

  const auto original_worker_count = dmInst->get_config().get_thread_number();
  struct WorkerCountRestore
  {
    int value;
    ~WorkerCountRestore() { dmInst->get_config().set_thread_number(value); }
  } restore{original_worker_count};

  const auto build = [&](int workers, ClusterSynthMetrics& metrics) {
    dmInst->get_config().set_thread_number(workers);
    return ClusterSynthesizer::build(input, &metrics);
  };
  ClusterSynthMetrics serial_metrics;
  const auto serial = build(1, serial_metrics);
  ASSERT_TRUE(serial.summary.success) << serial.summary.failure_reason;
  ClusterSynthMetrics parallel_metrics;
  const auto parallel = build(4, parallel_metrics);
  ASSERT_TRUE(parallel.summary.success) << parallel.summary.failure_reason;

  EXPECT_EQ(serial_metrics.depths, parallel_metrics.depths);
  EXPECT_EQ(serial_metrics.leaf_fanouts, parallel_metrics.leaf_fanouts);
  EXPECT_EQ(serial_metrics.internal_fanouts, parallel_metrics.internal_fanouts);
  EXPECT_DOUBLE_EQ(serial_metrics.routed_wirelength_um, parallel_metrics.routed_wirelength_um);
  EXPECT_DOUBLE_EQ(serial_metrics.buffer_area_um2, parallel_metrics.buffer_area_um2);
  EXPECT_EQ(serial_metrics.ascent_rounds, parallel_metrics.ascent_rounds);
  EXPECT_EQ(serial_metrics.first_zeno_round, 1U);
  EXPECT_EQ(serial_metrics.first_zeno_round, parallel_metrics.first_zeno_round);
  // The four near sinks merge, while the eighty isolated grid loads have
  // different source distances and all admit a full hop in the same round.
  EXPECT_EQ(serial_metrics.max_zeno_hops, input.loads.size() - 4U);
  EXPECT_EQ(serial_metrics.max_zeno_hops, parallel_metrics.max_zeno_hops);
  ASSERT_EQ(serial.output.propagation_arcs.size(), parallel.output.propagation_arcs.size());
  for (std::size_t index = 0U; index < serial.output.propagation_arcs.size(); ++index) {
    const auto& lhs = serial.output.propagation_arcs[index];
    const auto& rhs = parallel.output.propagation_arcs[index];
    EXPECT_EQ(lhs.inst->get_name(), rhs.inst->get_name());
    EXPECT_EQ(lhs.input_pin->get_location().get_x(), rhs.input_pin->get_location().get_x());
    EXPECT_EQ(lhs.input_pin->get_location().get_y(), rhs.input_pin->get_location().get_y());
    EXPECT_EQ(lhs.output_pin->get_location().get_x(), rhs.output_pin->get_location().get_x());
    EXPECT_EQ(lhs.output_pin->get_location().get_y(), rhs.output_pin->get_location().get_y());
  }
  const auto maximum_depth = std::ranges::max(serial_metrics.depths);
  EXPECT_LE(serial_metrics.ascent_rounds, maximum_depth * 2U);
  EXPECT_LT(serial_metrics.ascent_rounds, input.loads.size());
  expectLegalMaterializedTree(input, serial, serial_metrics);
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

const auto run_uc_MixedClosureRequiresSourceRoomAndFewerHubs = []() -> void {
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
};

TEST(UnifiedCluster, MixedClosureRequiresSourceRoomAndFewerHubs)
{
  run_uc_MixedClosureRequiresSourceRoomAndFewerHubs();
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

TEST(UnifiedCluster, RootClosureScale)
{
  const Point<int> source{100, 10000};
  ClusterFixture fixture(source, 4U, 220000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.06;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad({200100, 10000}, {.kind = LoadKind::kExistingClockBranch});
  for (int bank = 0; bank < 10; ++bank) {
    for (int column = 0; column < 25; ++column) {
      const int x = 5000 + column * 7500;
      const int y = 9800 + bank * 1200;
      input.placement.blockages.push_back({.bounds = {x, y, x + 1500, y + 400}});
    }
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads.front(), .children = {}}};
  AssignmentWork work;
  const auto start = std::chrono::steady_clock::now();
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, {0U}, work);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(closed);
  EXPECT_LT(elapsed, std::chrono::milliseconds(500)) << "repeater count: " << nodes.size() - 1U;
  ASSERT_EQ(closed->roots.size(), 1U);
  ASSERT_GT(nodes.size(), 2U);
  for (const auto& node : std::span(nodes).subspan(1U)) {
    ASSERT_TRUE(node.driver);
    const auto& pose = node.driver->placement;
    const auto& geometry = pose.geometry;
    const icts::Rect<int> box{pose.origin.get_x(), pose.origin.get_y(), pose.origin.get_x() + geometry.width_dbu, pose.origin.get_y() + geometry.height_dbu};
    EXPECT_TRUE(std::ranges::none_of(input.placement.blockages, [&](const auto& blockage) {
      return box.get_min_x() < blockage.bounds.get_max_x() && box.get_max_x() > blockage.bounds.get_min_x() && box.get_min_y() < blockage.bounds.get_max_y()
             && box.get_max_y() > blockage.bounds.get_min_y();
    }));
  }
}

TEST(UnifiedCluster, RootClosureOverlapBelowFanoutLimit)
{
  const Point<int> source{65000, 65000};
  ClusterFixture fixture(source, 32U, 150000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.48;
  input.max_cap_pf = 0.11;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  for (const auto endpoint : {Point<int>{125000, 5000}, Point<int>{123000, 3000}, Point<int>{125000, 125000}, Point<int>{123000, 127000},
                              Point<int>{5000, 125000}, Point<int>{3000, 123000}, Point<int>{5000, 5000}, Point<int>{3000, 7000}}) {
    fixture.addLoad(endpoint, {.kind = LoadKind::kExistingClockBranch});
  }
  for (int bank = 0; bank < 10; ++bank) {
    for (int column = 0; column < 25; ++column) {
      const int x = 5000 + column * 4800;
      const int y = 64800 + bank * 1200;
      input.placement.blockages.push_back({.bounds = {x, y, x + 1500, y + 400}});
    }
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  for (const auto& load : input.loads) {
    const double length_um = routing.distance(source, load.access_geom.point) / input.route_rc.dbu_per_um;
    const double reach_um = icts::clustering::RepeaterReachUm(*timing, routing, input.max_slew_ns, length_um);
    ASSERT_GT(reach_um, 0.0);
    const auto minimum = std::ceil(length_um / reach_um) - 1.0;
    ASSERT_GE(minimum, 18.0);
    ASSERT_LE(minimum, 28.0);
    frontier.push_back(nodes.size());
    nodes.push_back({.load = load, .children = {}});
  }
  AssignmentWork work;
  const auto start = std::chrono::steady_clock::now();
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(closed);
  EXPECT_LT(elapsed, std::chrono::milliseconds(500)) << "repeater count: " << nodes.size() - 1U;
  ASSERT_GE(*std::ranges::min_element(closed->metrics.depths), 18U);
  ASSERT_GT(closed->roots.size(), 1U);
  for (const auto& node : std::span(nodes).subspan(frontier.size())) {
    ASSERT_TRUE(node.driver);
    const auto& pose = node.driver->placement;
    const auto& geometry = pose.geometry;
    const icts::Rect<int> box{pose.origin.get_x(), pose.origin.get_y(), pose.origin.get_x() + geometry.width_dbu, pose.origin.get_y() + geometry.height_dbu};
    EXPECT_TRUE(std::ranges::none_of(input.placement.blockages, [&](const auto& blockage) {
      return box.get_min_x() < blockage.bounds.get_max_x() && box.get_max_x() > blockage.bounds.get_min_x() && box.get_min_y() < blockage.bounds.get_max_y()
             && box.get_max_y() > blockage.bounds.get_min_y();
    }));
  }
}

TEST(UnifiedCluster, ClosesFortyClockBranchesAcrossLargeMacroDies)
{
  for (const int die_um : {18000, 38000}) {
    SCOPED_TRACE(die_um);
    const int side = die_um * 10;
    const Point<int> source{side / 2, side / 2};
    ClusterFixture fixture(source, 40U, side, 20);
    auto& input = fixture.input;
    input.source.cap_limit_pf = 2.0;
    input.max_cap_pf = 0.116;
    input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
    for (int i = 0; i < 274; ++i) {
      const int x = (2 + i % 18) * side / 21;
      const int y = (2 + i / 18) * side / 19;
      const icts::Rect<int> bounds{x, y, x + side / 180, y + side / 240};
      input.placement.blockages.push_back({.bounds = bounds});
      input.obstructions.horizontal_blocked.push_back({bounds.get_min_x(), bounds.get_min_y(), bounds.get_max_x(), bounds.get_max_y()});
      input.obstructions.vertical_blocked.push_back({bounds.get_min_x(), bounds.get_min_y(), bounds.get_max_x(), bounds.get_max_y()});
    }
    auto gate = makeMaster().liberty;
    gate.clock_gate
        = icts::FastStaClockGateModel{.clock_port = gate.input_port, .output_port = gate.output_port, .enable_ports = {"EN"}, .output_expression = "A & EN"};
    for (int row = 0; row < 5; ++row) {
      for (int column = 0; column < 8; ++column) {
        const Point<int> point{(2 * column + 1) * side / 16, (2 * row + 1) * side / 10};
        fixture.addLoad(point, {.kind = LoadKind::kExistingClockBranch, .receiver_cell = &gate});
      }
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    ASSERT_TRUE(timing);
    EXPECT_NEAR(timing->masters().front().safe_wirelength_um, 530.0, 1.0);
    const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
    std::vector<ClusterNode> prefix;
    LoadGroup frontier;
    for (const auto& load : input.loads) {
      frontier.push_back(prefix.size());
      prefix.push_back({.load = load, .children = {}});
    }
    auto cache = icts::clustering::MakeRootClosureCache(input, *timing, routing);
    AssignmentWork work;
    auto nodes = prefix;
    const auto start = std::chrono::steady_clock::now();
    const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work, nullptr, nullptr, cache.get());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    ASSERT_TRUE(closed);
    const auto elapsed_s = std::chrono::duration<double>(elapsed).count();
    RecordProperty("cold_close_s_" + std::to_string(die_um), std::to_string(elapsed_s));
    EXPECT_LT(elapsed_s, 2.0);
    EXPECT_EQ(closed->metrics.terminal_count, frontier.size());
    EXPECT_GT(nodes.size(), frontier.size());
    auto replay_nodes = prefix;
    const auto replay = CloseTree(input, routing, placement, *timing, replay_nodes, frontier, work, nullptr, nullptr, cache.get());
    ASSERT_TRUE(replay);
    EXPECT_EQ(replay->roots, closed->roots);
    EXPECT_EQ(replay->metrics.depths, closed->metrics.depths);
    EXPECT_EQ(replay->metrics.edge_arrival_min_ns, closed->metrics.edge_arrival_min_ns);
    EXPECT_EQ(replay->metrics.edge_arrival_max_ns, closed->metrics.edge_arrival_max_ns);
    EXPECT_EQ(replay->metrics.routed_wirelength_um, closed->metrics.routed_wirelength_um);
    ASSERT_EQ(replay_nodes.size(), nodes.size());
    for (auto id = prefix.size(); id < nodes.size(); ++id) {
      EXPECT_EQ(replay_nodes[id].children, nodes[id].children);
      EXPECT_EQ(replay_nodes[id].load.access_geom.point, nodes[id].load.access_geom.point);
      ASSERT_TRUE(nodes[id].driver);
      ASSERT_TRUE(replay_nodes[id].driver);
      EXPECT_EQ(replay_nodes[id].driver->output, nodes[id].driver->output);
      EXPECT_EQ(replay_nodes[id].driver->master, nodes[id].driver->master);
    }
  }
}

TEST(UnifiedCluster, SharesPortEntriesThatCanDriveTheirBranchesTogether)
{
  ClusterFixture fixture({0, 40}, 4U, 1200);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.035;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.001;
  for (int y : {40, 60}) {
    fixture.addLoad({800, y});
    fixture.addLoad({810, y});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  LoadGroup frontier;
  for (std::size_t sink = 0U; sink < input.loads.size(); sink += 2U) {
    auto leaf = placement.select(std::span(input.loads).subspan(sink, 2U), input.source.polarity);
    ASSERT_TRUE(leaf);
    const auto leaf_id = nodes.size();
    nodes.push_back({leaf->load, {sink, sink + 1U}, std::move(leaf), 1U});
    auto entry = placement.selectAt(std::span(&nodes[leaf_id].load, 1U), input.source.polarity, {50, input.loads[sink].access_geom.point.get_y()});
    ASSERT_TRUE(entry);
    frontier.push_back(nodes.size());
    nodes.push_back({entry->load, {leaf_id}, std::move(entry), 2U});
  }
  AssignmentWork work;
  const auto tree = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  ASSERT_TRUE(tree);
  ASSERT_EQ(tree->roots.size(), 1U);
  const auto& entry = nodes[tree->roots.front()];
  EXPECT_EQ(entry.children.size(), 2U);
  EXPECT_EQ(tree->metrics.depths, std::vector<std::size_t>(input.loads.size(), 2U));
  const auto port = routing.measure(input.source.point, std::span(&entry.load, 1U));
  ASSERT_TRUE(port);
  EXPECT_LE(std::max(port->physical_load_pf, port->timing_load_pf), input.source.cap_limit_pf);
  ASSERT_TRUE(entry.driver);
  EXPECT_LE(entry.driver->route.loadPf(), input.max_cap_pf);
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
  const auto& late_sink = input.loads.back();
  const auto trace = [&](const auto& visit, const Pin* pin, Point<int> driver, double wire) -> std::optional<double> {
    wire += ManhattanDbu(driver, pin->get_location());
    if (pin == late_sink.pin) {
      return wire;
    }
    const auto stage = std::ranges::find(tree.output.propagation_arcs, pin, &icts::ClockPropagationArc::input_pin);
    if (stage != tree.output.propagation_arcs.end()) {
      for (const auto* child : stage->output_pin->get_net()->get_loads()) {
        if (const auto result = visit(visit, child, stage->output_pin->get_location(), wire)) {
          return result;
        }
      }
    }
    return std::nullopt;
  };
  const auto distance = trace(trace, tree.output.tree_output.root_input_pins.front(), source, 0.0);
  ASSERT_TRUE(distance);
  const auto snapping_dbu = input.placement.rows.front().pitch_y_dbu * metrics.depths.back();
  EXPECT_LE(*distance, ManhattanDbu(source, late_sink.access_geom.point) + snapping_dbu);
}

TEST(UnifiedCluster, WeakIntegratedGateUsesShortFirstHopAndLongerRepeaterHops)
{
  const Point<int> source{100, 10000};
  const Point<int> sink{18100, 10000};
  ClusterFixture fixture(source, 4U, 24000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.04;
  input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
  auto& gate = *input.source.liberty;
  gate.cell_master = "WEAK_ICG";
  gate.clock_gate
      = icts::FastStaClockGateModel{.clock_port = gate.input_port, .output_port = gate.output_port, .enable_ports = {"EN"}, .output_expression = "A & EN"};
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad(sink, {.kind = LoadKind::kExistingClockBranch});

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_EQ(result.output.tree_output.root_input_pins.size(), 1U);
  const double source_reach = (input.source.cap_limit_pf - input.masters.front().liberty.input_cap_pf) / input.route_rc.timing_capacitance_per_um_pf;
  const double first_hop = ManhattanDbu(source, result.output.tree_output.root_input_pins.front()->get_location()) / input.route_rc.dbu_per_um;
  EXPECT_GT(first_hop, 0.0);
  EXPECT_LE(first_hop, source_reach);
  ASSERT_GE(metrics.depths.front(), 2U);
  EXPECT_TRUE(std::ranges::any_of(result.output.inserted_nets, [&](const auto& net) {
    const auto* driver = net->get_driver();
    return ManhattanDbu(driver->get_location(), net->get_loads().front()->get_location()) / input.route_rc.dbu_per_um > source_reach;
  }));
  expectLegalMaterializedTree(input, result, metrics);
}

TEST(UnifiedCluster, WeakIntegratedGateClosesWithSlewLimitedFirstHopAndLowCapBuffer)
{
  constexpr double slew_limit = 0.12;
  const Point<int> source{100, 10000};
  for (const bool source_limited : {true, false}) {
    SCOPED_TRACE(source_limited ? "gate output transition" : "first buffer input transition");
    ClusterFixture fixture(source, 4U, 24000, 100);
    auto& input = fixture.input;
    input.source.cap_limit_pf = 0.05;
    input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
    auto& gate = *input.source.liberty;
    gate.cell_master = "WEAK_ICG";
    gate.clock_gate
        = icts::FastStaClockGateModel{.clock_port = gate.input_port, .output_port = gate.output_port, .enable_ports = {"EN"}, .output_expression = "A & EN"};
    gate.output_slew_limit_ns = source_limited ? slew_limit : input.max_slew_ns;
    for (auto& table : gate.timing_arc.slew_tables) {
      table.values.clear();
      for (const double slew : table.axes[0].values) {
        for (const double cap : table.axes[1].values) {
          table.values.push_back(0.02 + 0.5 * slew + 8.0 * cap);
        }
      }
    }
    auto& small = input.masters.front();
    small.liberty.input_cap_pf = 0.004;
    small.liberty.input_slew_limit_ns = source_limited ? input.max_slew_ns : slew_limit;
    auto large = small;
    large.liberty.cell_master = "LARGE_BUF";
    large.liberty.input_cap_pf = 0.018;
    large.liberty.area_um2 = 2.0 * small.liberty.area_um2;
    input.masters.push_back(large);
    input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
    fixture.addLoad({12100, 10000}, {.kind = LoadKind::kExistingClockBranch});

    const auto loaded = StageTimingModel::evaluateDriver(gate, input.source.slew_ns, large.liberty.input_cap_pf, icts::FastStaAnalysisKind::kLate);
    ASSERT_TRUE(loaded);
    ASSERT_LT(large.liberty.input_cap_pf, input.source.cap_limit_pf);
    EXPECT_GT(std::ranges::max(loaded->worst_slew_ns), slew_limit);
    const double cap_only_reach_um = (input.source.cap_limit_pf - large.liberty.input_cap_pf) / input.route_rc.timing_capacitance_per_um_pf;
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    ASSERT_TRUE(timing);
    const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
    std::vector<ClusterNode> nodes{{.load = input.loads.front(), .children = {}}};
    AssignmentWork work;
    const auto closed = CloseTree(input, routing, placement, *timing, nodes, {0U}, work);
    ASSERT_TRUE(closed);
    ASSERT_EQ(closed->roots.size(), 1U);
    const auto& entrance = nodes[closed->roots.front()];
    ASSERT_TRUE(entrance.driver);
    EXPECT_EQ(entrance.driver->master->driver.liberty.cell_master, input.masters.front().liberty.cell_master);
    EXPECT_LT(placement.sourceDistanceUm(entrance.load), cap_only_reach_um);

    ClusterSynthMetrics metrics;
    const auto result = ClusterSynthesizer::build(input, &metrics);
    ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
    ASSERT_EQ(result.output.tree_output.root_input_pins.size(), 1U);
    const auto* first = result.output.tree_output.root_input_pins.front();
    ASSERT_NE(first->get_inst(), nullptr);
    EXPECT_EQ(first->get_inst()->get_cell_master(), input.masters.front().liberty.cell_master);
    const auto& receiver = input.masters.front().liberty;
    const ClockLoad first_load{.access_geom = {.point = first->get_location()}, .pin_cap_pf = receiver.input_cap_pf, .receiver_cell = &receiver};
    const auto route = routing.measure(source, std::span(&first_load, 1U));
    ASSERT_TRUE(route);
    EXPECT_GT(route->wirelength_um, 0.0);
    EXPECT_LT(route->wirelength_um, cap_only_reach_um);
    const auto response = StageTimingModel::evaluateDriver(gate, input.source.slew_ns, route->timing_load_pf, icts::FastStaAnalysisKind::kLate);
    ASSERT_TRUE(response);
    EXPECT_LE(std::ranges::max(response->worst_slew_ns), gate.output_slew_limit_ns);
    const auto child = StageTimingModel::evaluateChild(*response, route->elmore_ns.front(), &receiver);
    EXPECT_LE(std::ranges::max(child.worst_slew_ns), receiver.input_slew_limit_ns);
    expectLegalMaterializedTree(input, result, metrics);
  }
}

TEST(UnifiedCluster, WeakSourceMultiStageEntranceClosure)
{
  const Point<int> source{100, 10000};
  ClusterFixture fixture(source, 32U, 24000, 100);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00075, .timing_capacitance_per_um_pf = 0.00075};
  input.source.slew_ns = {1.7, 1.7};
  input.source.liberty = makeMaster().liberty;
  auto& gate = *input.source.liberty;
  gate.clock_gate
      = icts::FastStaClockGateModel{.clock_port = gate.input_port, .output_port = gate.output_port, .enable_ports = {"EN"}, .output_expression = "A & EN"};
  for (auto& table : gate.timing_arc.slew_tables) {
    table.axes.front().values = {0.0, 0.5, 1.7, 2.0};
    table.values.clear();
    for (const auto slew : table.axes.front().values) {
      for (const auto cap : table.axes.back().values) {
        table.values.push_back(0.055 + 0.20 * slew + 3.0 * cap);
      }
    }
  }
  auto& buffer = input.masters.front().liberty;
  buffer.input_cap_pf = 0.024;
  constexpr int spacing_dbu = 2500;
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 6; ++column) {
      fixture.addLoad({1550 + spacing_dbu * column, 7500 + spacing_dbu * row}, {.kind = LoadKind::kExistingClockBranch});
      input.loads.back().pin_cap_pf = buffer.input_cap_pf;
    }
  }
  // Even perfectly paired legs exceed the capacity of one entrance repeater.
  ASSERT_GT((input.loads.size() / 2U) * buffer.input_cap_pf, buffer.output_cap_limit_pf);
  const auto at_cap = [&](double cap) { return StageTimingModel::evaluateDriver(gate, input.source.slew_ns, cap, icts::FastStaAnalysisKind::kLate); };
  const auto one = at_cap(buffer.input_cap_pf);
  const auto two = at_cap(2.0 * buffer.input_cap_pf);
  ASSERT_TRUE(one);
  ASSERT_TRUE(two);
  EXPECT_TRUE(one->acceptsSlew({}, gate.output_slew_limit_ns));
  EXPECT_FALSE(two->acceptsSlew({}, gate.output_slew_limit_ns));

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  ASSERT_GT(spacing_dbu / input.route_rc.dbu_per_um, timing->masters().front().safe_wirelength_um);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  for (const auto& load : input.loads) {
    frontier.push_back(nodes.size());
    nodes.push_back({.load = load, .children = {}});
  }
  AssignmentWork work;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  ASSERT_TRUE(closed);
  EXPECT_TRUE(closed->metrics.used_final_buffer_level);
  EXPECT_EQ(closed->roots.size(), 1U);
  EXPECT_EQ(closed->metrics.terminal_count, input.loads.size());

  ClusterSynthMetrics metrics, repeat_metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  const auto repeat = ClusterSynthesizer::build(input, &repeat_metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_TRUE(repeat.summary.success) << repeat.summary.failure_reason;
  ASSERT_EQ(result.output.tree_output.root_input_pins.size(), 1U);
  ASSERT_EQ(repeat.output.tree_output.root_input_pins.size(), 1U);
  const auto hop = ManhattanDbu(source, result.output.tree_output.root_input_pins.front()->get_location()) / input.route_rc.dbu_per_um;
  EXPECT_LE(hop, (0.035 - buffer.input_cap_pf) / input.route_rc.timing_capacitance_per_um_pf);
  EXPECT_EQ(metrics.depths, repeat_metrics.depths);
  EXPECT_EQ(metrics.edge_arrival_min_ns, repeat_metrics.edge_arrival_min_ns);
  EXPECT_EQ(metrics.edge_arrival_max_ns, repeat_metrics.edge_arrival_max_ns);
  ASSERT_EQ(result.output.propagation_arcs.size(), repeat.output.propagation_arcs.size());
  for (std::size_t i = 0U; i < result.output.propagation_arcs.size(); ++i) {
    const auto& a = result.output.propagation_arcs[i];
    const auto& b = repeat.output.propagation_arcs[i];
    EXPECT_EQ(a.input_pin->get_location(), b.input_pin->get_location());
    EXPECT_EQ(a.output_pin->get_location(), b.output_pin->get_location());
    EXPECT_EQ(a.inst->get_cell_master(), b.inst->get_cell_master());
    const auto& a_loads = a.output_pin->get_net()->get_loads();
    const auto& b_loads = b.output_pin->get_net()->get_loads();
    ASSERT_EQ(a_loads.size(), b_loads.size());
    for (std::size_t j = 0U; j < a_loads.size(); ++j) {
      EXPECT_EQ(a_loads[j]->get_name(), b_loads[j]->get_name());
    }
  }
  expectLegalMaterializedTree(input, result, metrics);
}

TEST(UnifiedCluster, WeakSourceMultiStageEntranceFollowsRoutedProgressAroundMacro)
{
  const Point<int> source{300, 500};
  ClusterFixture fixture(source, 4U, 1000);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.018;
  input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  input.masters.front().liberty.output_cap_limit_pf = 0.075;
  const icts::ClockWireRect wall{400, 100, 650, 900};
  input.obstructions = {{wall}, {wall}, {wall}};
  input.placement.blockages.push_back({.bounds = {400, 100, 650, 900}, .max_density = std::nullopt});
  for (const int y : {400, 600}) {
    fixture.addLoad({651, y}, {.kind = LoadKind::kExistingClockBranch});
  }

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  ASSERT_GT(routing.distance(input.loads[0].access_geom.point, input.loads[1].access_geom.point) / input.route_rc.dbu_per_um,
            2.0 * input.masters.front().liberty.output_cap_limit_pf / input.route_rc.capacitance_per_um_pf);
  for (const auto& load : input.loads) {
    const auto hop = AdvanceIsolatedLoad(input, routing, placement, *timing, load, source, true);
    ASSERT_TRUE(hop);
    EXPECT_GE(ManhattanDbu(source, hop->load.access_geom.point), ManhattanDbu(source, load.access_geom.point));
    EXPECT_LT(placement.sourceDistanceUm(hop->load), placement.sourceDistanceUm(load));
  }
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}}, {.load = input.loads[1], .children = {}}};
  AssignmentWork work;
  EXPECT_FALSE(CloseTree(input, routing, placement, *timing, nodes, {0U, 1U}, work));
  const auto closed = icts::clustering::RecoverSourceClosure(input, routing, placement, *timing, nodes, {0U, 1U});
  ASSERT_TRUE(closed);
  ASSERT_EQ(closed->roots.size(), 1U);
  EXPECT_EQ(closed->metrics.terminal_count, 2U);
  EXPECT_GT(std::ranges::min(closed->metrics.depths), 2U);
  const auto result = MaterializeTree(input, nodes, closed->roots);
  expectLegalMaterializedTree(input, result, closed->metrics);
}

TEST(UnifiedCluster, WeakSourceAddsSmallPreDriverForCoincidentHeavyRoot)
{
  const Point<int> source{100, 100};
  ClusterFixture fixture(source, 4U);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.05;
  input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
  auto& gate = *input.source.liberty;
  gate.output_slew_limit_ns = 0.15;
  for (auto& table : gate.timing_arc.slew_tables) {
    table.values.clear();
    for (const auto slew : table.axes[0].values) {
      for (const auto cap : table.axes[1].values) {
        table.values.push_back(0.02 + 0.5 * slew + 8.0 * cap);
      }
    }
  }
  auto& small = input.masters.front();
  small.liberty.input_cap_pf = 0.004;
  small.geometry.output_offset_dbu = {3, 0};
  auto heavy = small;
  heavy.liberty.cell_master = "HEAVY_BUF";
  heavy.liberty.input_cap_pf = 0.024;
  heavy.liberty.area_um2 *= 2.0;
  heavy.geometry.output_offset_dbu = {0, 0};
  input.masters.push_back(heavy);
  fixture.addLoad({110, 100}, {.kind = LoadKind::kExistingClockBranch});

  const auto response = StageTimingModel::evaluateDriver(gate, input.source.slew_ns, heavy.liberty.input_cap_pf, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(response);
  EXPECT_GT(std::ranges::max(response->worst_slew_ns), gate.output_slew_limit_ns);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  auto root = placement.selectRepeaterAt(input.loads.front(), source, input.source.cap_limit_pf, icts::clustering::SingleLoadFallback::kAllow,
                                         &timing->masters().back());
  ASSERT_TRUE(root);
  ASSERT_EQ(root->load.access_geom.point, source);
  std::vector<ClusterNode> nodes{{.load = input.loads.front(), .children = {}},
                                 {.load = root->load, .children = {0U}, .driver = std::move(root), .height = 1U}};
  AssignmentWork work;
  EXPECT_FALSE(CloseTree(input, routing, placement, *timing, nodes, {1U}, work));
  const auto closed = icts::clustering::RecoverSourceClosure(input, routing, placement, *timing, nodes, {1U});
  ASSERT_TRUE(closed);
  ASSERT_EQ(closed->roots.size(), 1U);
  const auto& entrance = nodes[closed->roots.front()];
  ASSERT_TRUE(entrance.driver);
  EXPECT_EQ(entrance.driver->master->driver.liberty.cell_master, input.masters.front().liberty.cell_master);
  EXPECT_EQ(entrance.children, LoadGroup{1U});
  EXPECT_EQ(closed->metrics.depths, LoadGroup{2U});
  const auto result = MaterializeTree(input, nodes, closed->roots);
  expectLegalMaterializedTree(input, result, closed->metrics);
}

TEST(UnifiedCluster, WeakSourceRecoversLongLegsBeyondFixedHopBudget)
{
  const Point<int> source{3000, 5000};
  ClusterFixture fixture(source, 4U, 10000);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.018;
  input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  input.masters.front().liberty.output_cap_limit_pf = 0.075;
  const icts::ClockWireRect wall{4000, 1000, 6500, 9000};
  input.obstructions = {{wall}, {wall}, {wall}};
  input.placement.blockages.push_back({.bounds = {4000, 1000, 6500, 9000}, .max_density = std::nullopt});
  fixture.addLoad({6501, 4000}, {.kind = LoadKind::kExistingClockBranch});
  fixture.addLoad({6501, 6000}, {.kind = LoadKind::kExistingClockBranch});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  ASSERT_GT(placement.sourceDistanceUm(input.loads.front()), 128.0 * input.masters.front().liberty.output_cap_limit_pf / input.route_rc.capacitance_per_um_pf);
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}}, {.load = input.loads[1], .children = {}}};
  const auto closed = icts::clustering::RecoverSourceClosure(input, routing, placement, *timing, nodes, {0U, 1U});
  ASSERT_TRUE(closed);
  ASSERT_EQ(closed->roots.size(), 1U);
  EXPECT_EQ(closed->metrics.terminal_count, 2U);
  EXPECT_GT(std::ranges::min(closed->metrics.depths), 128U);
  const auto result = MaterializeTree(input, nodes, closed->roots);
  expectLegalMaterializedTree(input, result, closed->metrics);
}

TEST(UnifiedCluster, WeakSourceRecoversAcrossPlacementOnlyBlockage)
{
  const Point<int> source{80, 500};
  ClusterFixture fixture(source, 4U, 1000);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.018;
  input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  input.masters.front().liberty.output_cap_limit_pf = 0.075;
  input.placement.blockages.push_back({.bounds = {180, 0, 300, 800}, .max_density = std::nullopt});
  input.placement.blockages.push_back({.bounds = {380, 200, 500, 1000}, .max_density = std::nullopt});
  input.placement.blockages.push_back({.bounds = {590, 0, 720, 800}, .max_density = std::nullopt});
  fixture.addLoad({865, 480}, {.kind = LoadKind::kExistingClockBranch});
  fixture.addLoad({865, 520}, {.kind = LoadKind::kExistingClockBranch});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}}, {.load = input.loads[1], .children = {}}};
  const auto closed = icts::clustering::RecoverSourceClosure(input, routing, placement, *timing, nodes, {0U, 1U});
  ASSERT_TRUE(closed);
  ASSERT_EQ(closed->roots.size(), 1U);
  EXPECT_EQ(closed->metrics.terminal_count, 2U);
  const auto result = MaterializeTree(input, nodes, closed->roots);
  expectLegalMaterializedTree(input, result, closed->metrics);
}

TEST(UnifiedCluster, PrimaryInputPortRecoversMultiStageEntranceAroundMacro)
{
  const Point<int> source{300, 500};
  ClusterFixture fixture(source, 4U, 1000);
  auto& input = fixture.input;
  ASSERT_FALSE(input.source.liberty.has_value());
  input.source.cap_limit_pf = 0.018;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  input.masters.front().liberty.output_cap_limit_pf = 0.075;
  const icts::ClockWireRect wall{400, 100, 650, 900};
  input.obstructions = {{wall}, {wall}, {wall}};
  input.placement.blockages.push_back({.bounds = {400, 100, 650, 900}, .max_density = std::nullopt});
  for (const int y : {400, 600}) {
    fixture.addLoad({651, y}, {.kind = LoadKind::kExistingClockBranch});
  }

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}}, {.load = input.loads[1], .children = {}}};
  AssignmentWork work;
  EXPECT_FALSE(CloseTree(input, routing, placement, *timing, nodes, {0U, 1U}, work));
  const auto closed = icts::clustering::RecoverSourceClosure(input, routing, placement, *timing, nodes, {0U, 1U});
  ASSERT_TRUE(closed);
  ASSERT_EQ(closed->roots.size(), 1U);
  EXPECT_EQ(closed->metrics.terminal_count, 2U);
  EXPECT_GT(std::ranges::min(closed->metrics.depths), 2U);
  const auto result = MaterializeTree(input, nodes, closed->roots);
  expectLegalMaterializedTree(input, result, closed->metrics);
}

TEST(UnifiedCluster, PrimaryInputPortSynthesizesAcrossPlacementMacroWall)
{
  const Point<int> source{80, 500};
  ClusterFixture fixture(source, 4U, 1000);
  auto& input = fixture.input;
  ASSERT_FALSE(input.source.liberty.has_value());
  input.source.cap_limit_pf = 0.018;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  input.masters.front().liberty.output_cap_limit_pf = 0.075;
  input.placement.blockages.push_back({.bounds = {180, 0, 300, 800}, .max_density = std::nullopt});
  input.placement.blockages.push_back({.bounds = {380, 200, 500, 1000}, .max_density = std::nullopt});
  input.placement.blockages.push_back({.bounds = {590, 0, 720, 800}, .max_density = std::nullopt});
  fixture.addLoad({865, 480});
  fixture.addLoad({865, 520});

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success);
  EXPECT_EQ(metrics.terminal_count, 2U);
  EXPECT_GT(std::ranges::min(metrics.depths), 1U);
  expectLegalMaterializedTree(input, result, metrics);
}

TEST(UnifiedCluster, IrreducibleBlockedTerminalUsesStrongestLegalLeafDriver)
{
  const Point<int> source{80, 500};
  ClusterFixture fixture(source, 4U, 2000);
  auto& input = fixture.input;
  input.max_cap_pf = 0.08;
  input.source.cap_limit_pf = 0.15;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  input.route_rc.resistance_per_um_ohm = 0.05;
  input.masters.front().liberty.output_cap_limit_pf = 0.10;
  auto strong = makeMaster(false, 0.50);
  strong.liberty.cell_master = "STRONG_BUF";
  strong.liberty.area_um2 = 2.0 * input.masters.front().liberty.area_um2;
  input.masters.push_back(strong);
  // Block placement around the far macro pin so the nearest legal site exceeds max_cap_pf (0.08 pF)
  // while remaining within STRONG_BUF's Liberty cap limit (0.50 pF).
  input.placement.blockages.push_back({.bounds = {900, 0, 2000, 2000}, .max_density = std::nullopt});
  fixture.addLoad({200, 500});
  fixture.addLoad({1600, 500}, {.kind = LoadKind::kSinkMacro});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  EXPECT_FALSE(placement.select(std::span(&input.loads[1], 1U), Polarity::kNonInverted));

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  EXPECT_EQ(metrics.terminal_count, 2U);
  const bool used_strong = std::ranges::any_of(result.output.inserted_insts,
                                               [](const auto& inst) { return inst->get_cell_master() == "STRONG_BUF"; });
  EXPECT_TRUE(used_strong);
}

TEST(UnifiedCluster, IrreducibleMacroArrayTerminalSurvivesWireSlewExcess)
{
  const Point<int> source{80, 500};
  ClusterFixture fixture(source, 4U, 2000);
  auto& input = fixture.input;
  input.max_cap_pf = 0.08;
  input.source.cap_limit_pf = 0.15;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  input.route_rc.resistance_per_um_ohm = 2.0;
  input.masters.front().liberty.output_cap_limit_pf = 0.50;
  // Block placement across the entire macro array so even the closest legal site yields
  // wire cap > max_cap_pf and Elmore wire slew > receiver slew_limit_ns.
  input.placement.blockages.push_back({.bounds = {800, 0, 2000, 2000}, .max_density = std::nullopt});
  fixture.addLoad({200, 500});
  fixture.addLoad({1800, 500}, {.kind = LoadKind::kSinkMacro, .slew_limit_ns = 0.05});

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  EXPECT_EQ(metrics.terminal_count, 2U);
  EXPECT_FALSE(result.output.inserted_insts.empty());
}

TEST(UnifiedCluster, PrimaryInputPortGuidedEntranceDetoursAroundRowCutPeninsula)
{
  const Point<int> source{15, 820};
  ClusterFixture fixture(source, 4U, 1000);
  auto& input = fixture.input;
  ASSERT_FALSE(input.source.liberty.has_value());
  input.source.cap_limit_pf = 0.018;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  input.masters.front().liberty.output_cap_limit_pf = 0.075;
  // Build a C-shaped row layout with NO explicit placement blockages:
  // bottom band Y=[100,260] X=[100,900], right corridor Y=[260,740] X=[760,900],
  // top band Y=[740,900] X=[20,900]. A solid row-cut macro peninsula occupies
  // X=[0,760], Y=[260,740], forcing the lower root to detour east -> north -> west.
  input.placement.rows.clear();
  const auto add_row_band = [&](int x0, int x1, int y0, int y1) {
    const int pitch_y = 10;
    input.placement.rows.push_back({
        .name = "band_" + std::to_string(y0),
        .site_name = "core",
        .origin = {x0, y0},
        .count_x = x1 - x0,
        .count_y = (y1 - y0) / pitch_y,
        .pitch_x_dbu = 1,
        .pitch_y_dbu = pitch_y,
        .site_width_dbu = 1,
        .site_height_dbu = 4,
    });
  };
  add_row_band(100, 900, 100, 260);
  add_row_band(760, 900, 260, 740);
  add_row_band(20, 900, 740, 900);
  // Individual macro footprints separated by wide row-cut channels (not merged by gap_pad).
  input.placement.footprints.push_back({.bounds = {50, 300, 300, 700}, .hard_obstacle = true});
  input.placement.footprints.push_back({.bounds = {400, 300, 680, 700}, .hard_obstacle = true});
  fixture.addLoad({25, 820}, {.kind = LoadKind::kExistingClockBranch});
  fixture.addLoad({220, 250}, {.kind = LoadKind::kExistingClockBranch});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}}, {.load = input.loads[1], .children = {}}};
  AssignmentWork work;
  EXPECT_FALSE(CloseTree(input, routing, placement, *timing, nodes, {0U, 1U}, work));
  const auto closed = icts::clustering::RecoverSourceClosure(input, routing, placement, *timing, nodes, {0U, 1U});
  ASSERT_TRUE(closed);
  EXPECT_EQ(closed->metrics.terminal_count, 2U);
  const auto result = MaterializeTree(input, nodes, closed->roots);
  expectLegalMaterializedTree(input, result, closed->metrics);
}

auto expectIdenticalClosure(const ClosedTree& a, const ClosedTree& b, const std::vector<ClusterNode>& a_nodes, const std::vector<ClusterNode>& b_nodes) -> void
{
  EXPECT_EQ(a.roots, b.roots);
  EXPECT_EQ(a.candidate_kind, b.candidate_kind);
  EXPECT_EQ(a.direct_roots, b.direct_roots);
  const auto scalars = [](const ClusterSynthMetrics& m) {
    const auto bits = [](double value) { return std::bit_cast<std::uint64_t>(value); };
    return std::array{bits(m.arrival_min_ns),           bits(m.arrival_max_ns),           bits(m.weighted_arrival_sum_ns),
                      bits(m.switching_energy_pj),      bits(m.edge_arrival_min_ns[0]),   bits(m.edge_arrival_min_ns[1]),
                      bits(m.edge_arrival_max_ns[0]),   bits(m.edge_arrival_max_ns[1]),   bits(m.intrinsic_source_delay_ns),
                      bits(m.source_cell_delay_min_ns), bits(m.source_cell_delay_max_ns), bits(m.routed_wirelength_um),
                      bits(m.buffer_area_um2)};
  };
  EXPECT_EQ(scalars(a.metrics), scalars(b.metrics));
  EXPECT_EQ(a.metrics.depths, b.metrics.depths);
  EXPECT_EQ(a.metrics.leaf_fanouts, b.metrics.leaf_fanouts);
  EXPECT_EQ(a.metrics.internal_fanouts, b.metrics.internal_fanouts);
  EXPECT_EQ(a.metrics.checked_net_count, b.metrics.checked_net_count);
  EXPECT_EQ(a.metrics.terminal_count, b.metrics.terminal_count);
  EXPECT_EQ(a.metrics.nearest_queries, b.metrics.nearest_queries);
  EXPECT_EQ(a.metrics.candidates_scored, b.metrics.candidates_scored);
  EXPECT_EQ(a.metrics.ascent_rounds, b.metrics.ascent_rounds);
  EXPECT_EQ(a.metrics.first_zeno_round, b.metrics.first_zeno_round);
  EXPECT_EQ(a.metrics.max_zeno_hops, b.metrics.max_zeno_hops);
  EXPECT_EQ(a.metrics.used_final_buffer_level, b.metrics.used_final_buffer_level);
  ASSERT_EQ(a_nodes.size(), b_nodes.size());
  for (std::size_t id = 0U; id < a_nodes.size(); ++id) {
    EXPECT_EQ(a_nodes[id].children, b_nodes[id].children);
    EXPECT_EQ(a_nodes[id].load.access_geom.point, b_nodes[id].load.access_geom.point);
    EXPECT_EQ(a_nodes[id].height, b_nodes[id].height);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(a_nodes[id].load.arrival_min_ns), std::bit_cast<std::uint64_t>(b_nodes[id].load.arrival_min_ns));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(a_nodes[id].load.arrival_max_ns), std::bit_cast<std::uint64_t>(b_nodes[id].load.arrival_max_ns));
    ASSERT_EQ(a_nodes[id].driver.has_value(), b_nodes[id].driver.has_value());
    if (a_nodes[id].driver) {
      EXPECT_EQ(a_nodes[id].driver->output, b_nodes[id].driver->output);
      EXPECT_EQ(a_nodes[id].driver->master, b_nodes[id].driver->master);
      EXPECT_EQ(a_nodes[id].driver->anchor, b_nodes[id].driver->anchor);
      EXPECT_EQ(a_nodes[id].driver->placement.origin, b_nodes[id].driver->placement.origin);
      EXPECT_EQ(a_nodes[id].driver->placement.orientation, b_nodes[id].driver->placement.orientation);
    }
  }
}

TEST(UnifiedCluster, DeepTreeCompactAndClosureEquivalenceAndSpeed)
{
  using icts::clustering::ClosureMemoization;
  using icts::clustering::CompactClosedTree;
  const Point<int> source{100, 1000};
  ClusterFixture fixture(source, 8U, 110000, 10);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.10;
  input.source.default_port_cap_budget = true;
  input.source.early_slew_ns = icts::EdgeValues{0.031, 0.029};
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00075, .timing_capacitance_per_um_pf = 0.00075};
  constexpr std::size_t lanes = 24U;
  constexpr int depth = 64;
  constexpr int spacing = 1500;
  constexpr int near = 800;
  for (std::size_t lane = 0; lane < lanes; ++lane) {
    fixture.addLoad({near + depth * spacing, 1000 + static_cast<int>(lane) * 10}, {.arrival_max_ns = 0.001 * lane});
  }

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
  std::vector<ClusterNode> prefix;
  for (const auto& load : input.loads) {
    prefix.push_back({.load = load, .children = {}});
  }
  LoadGroup trunks;
  for (std::size_t lane = 0; lane < lanes; ++lane) {
    auto child = lane;
    const auto y = input.loads[lane].access_geom.point.get_y();
    for (int stage = depth - 1; stage >= 0; --stage) {
      auto driver = placement.selectAt(std::span(&prefix[child].load, 1U), input.source.polarity, {near + stage * spacing, y});
      ASSERT_TRUE(driver) << "lane " << lane << ", stage " << stage;
      const auto height = prefix[child].height + 1U;
      const auto id = prefix.size();
      prefix.push_back({driver->load, {child}, std::move(driver), height});
      child = id;
    }
    trunks.push_back(child);
  }
  LoadGroup frontier;
  constexpr std::size_t lanes_per_root = 6U;
  for (std::size_t lane = 0; lane < lanes; lane += lanes_per_root) {
    LoadGroup children(trunks.begin() + lane, trunks.begin() + lane + lanes_per_root);
    std::vector<ClockLoad> loads;
    for (const auto id : children) {
      loads.push_back(prefix[id].load);
    }
    const auto y = input.loads[lane].access_geom.point.get_y();
    auto driver = placement.selectAt(loads, input.source.polarity, {400, y});
    ASSERT_TRUE(driver);
    frontier.push_back(prefix.size());
    prefix.push_back({driver->load, std::move(children), std::move(driver), depth + 1U});
  }
  ASSERT_GE(prefix.size(), 1500U);

  auto nodes = prefix;
  AssignmentWork work;
  const auto started = std::chrono::steady_clock::now();
  auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  const auto close_elapsed = std::chrono::steady_clock::now() - started;
  ASSERT_TRUE(closed);
  EXPECT_GE(std::ranges::min(closed->metrics.depths), 60U);
  EXPECT_GE(closed->metrics.checked_net_count, 1500U);
  auto reference_nodes = prefix;
  AssignmentWork reference_work;
  auto reference
      = CloseTree(input, routing, placement, *timing, reference_nodes, frontier, reference_work, nullptr, nullptr, nullptr, ClosureMemoization::kDisabled);
  ASSERT_TRUE(reference);
  expectIdenticalClosure(*closed, *reference, nodes, reference_nodes);
  const auto original_net_count = closed->metrics.checked_net_count;
  const auto compact_started = std::chrono::steady_clock::now();
  CompactClosedTree(input, routing, placement, *timing, nodes, *closed);
  const auto compact_elapsed = std::chrono::steady_clock::now() - compact_started;
  CompactClosedTree(input, routing, placement, *timing, reference_nodes, *reference, ClosureMemoization::kDisabled);
  expectIdenticalClosure(*closed, *reference, nodes, reference_nodes);
  EXPECT_LT(closed->metrics.checked_net_count, original_net_count);
  EXPECT_GE(std::ranges::min(closed->metrics.depths), 60U);
  const auto seconds = std::chrono::duration<double>(close_elapsed + compact_elapsed).count();
  RecordProperty("close_and_compact_seconds", std::to_string(seconds));
  EXPECT_LT(seconds, 2.0);
}

const auto run_uc_SingleRootDeepTreeCompactEquivalenceAndSpeed = []() -> void {
  using icts::clustering::ClosureMemoization;
  using icts::clustering::CompactClosedTree;
  const auto exercise = [](std::size_t lanes, int depth, std::size_t minimum_nodes, bool compare_reference) {
    const Point<int> source{100, 1000};
    ClusterFixture fixture(source, 8U, 210000, 10);
    auto& input = fixture.input;
    input.source.cap_limit_pf = 0.10;
    input.target_skew_ns = 0.25;
    input.source.early_slew_ns = icts::EdgeValues{0.031, 0.029};
    input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00075, .timing_capacitance_per_um_pf = 0.00075};
    constexpr int near = 800;
    constexpr int spacing = 1500;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
      fixture.addLoad({near + depth * spacing, 1000 + static_cast<int>(lane) * 20}, {.arrival_max_ns = 0.001 * lane});
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    ASSERT_TRUE(timing);
    const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
    std::vector<ClusterNode> nodes;
    for (const auto& load : input.loads) {
      nodes.push_back({.load = load, .children = {}});
    }
    const auto add_driver = [&](LoadGroup children, Point<int> point) -> std::optional<std::size_t> {
      std::vector<ClockLoad> loads;
      std::size_t height = 0;
      for (const auto id : children) {
        loads.push_back(nodes[id].load);
        height = std::max(height, nodes[id].height + 1U);
      }
      auto driver = placement.selectAt(loads, input.source.polarity, point);
      if (!driver) {
        return std::nullopt;
      }
      const auto id = nodes.size();
      nodes.push_back({driver->load, std::move(children), std::move(driver), height});
      return id;
    };
    LoadGroup branches, hubs;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
      auto child = lane;
      const auto y = input.loads[lane].access_geom.point.get_y();
      for (int stage = depth - 1; stage >= 0; --stage) {
        const auto x = near + stage * spacing;
        // Short off-axis legs can be bypassed. Adjacent lanes also offer
        // repeater joins under each hub, while full-length legs retain depth.
        if (stage == depth - 2 || (compare_reference && stage == depth / 2)) {
          const auto short_leg = add_driver({child}, {x + 200, y + 30});
          ASSERT_TRUE(short_leg) << lane << ", " << stage;
          child = *short_leg;
        }
        const auto leg = add_driver({child}, {x, y});
        ASSERT_TRUE(leg) << lane << ", " << stage;
        child = *leg;
      }
      branches.push_back(child);
      if (branches.size() == 4U) {
        const auto hub = add_driver(std::move(branches), {400, y});
        ASSERT_TRUE(hub);
        hubs.push_back(*hub);
        branches.clear();
      }
    }
    ASSERT_TRUE(branches.empty());
    const auto root = add_driver(std::move(hubs), {200, 1000});
    ASSERT_TRUE(root);
    AssignmentWork work;
    auto closed = CloseTree(input, routing, placement, *timing, nodes, {*root}, work);
    ASSERT_TRUE(closed);
    ASSERT_EQ(closed->roots.size(), 1U);
    ASSERT_GE(closed->metrics.checked_net_count - 1U + input.loads.size(), minimum_nodes);
    ASSERT_GE(std::ranges::min(closed->metrics.depths), static_cast<std::size_t>(depth));
    const auto original_net_count = closed->metrics.checked_net_count;
    const auto initial_depth = std::ranges::min(closed->metrics.depths);
    auto reference = *closed;
    auto reference_nodes = compare_reference ? nodes : std::vector<ClusterNode>{};
    const auto started = std::chrono::steady_clock::now();
    CompactClosedTree(input, routing, placement, *timing, nodes, *closed);
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - started;
    ::testing::Test::RecordProperty(compare_reference ? "single_root_equivalence_seconds" : "single_root_large_seconds", std::to_string(elapsed.count()));
    ASSERT_EQ(closed->roots.size(), 1U);
    ASSERT_GT(original_net_count, closed->metrics.checked_net_count + 10U) << lanes << " lanes";
    ::testing::Test::RecordProperty(compare_reference ? "single_root_equivalence_removed_drivers" : "single_root_large_removed_drivers",
                                    std::to_string(original_net_count - closed->metrics.checked_net_count));
    ::testing::Test::RecordProperty(compare_reference ? "single_root_equivalence_initial_depth" : "single_root_large_initial_depth",
                                    std::to_string(initial_depth));
    if (compare_reference) {
      CompactClosedTree(input, routing, placement, *timing, reference_nodes, reference, ClosureMemoization::kDisabled);
      expectIdenticalClosure(*closed, reference, nodes, reference_nodes);
    } else {
      EXPECT_LT(elapsed.count(), 2.0);
    }
  };
  exercise(8U, 80, 600U, true);
  exercise(20U, 124, 2500U, false);
};

TEST(UnifiedCluster, SingleRootDeepTreeCompactEquivalenceAndSpeed)
{
  run_uc_SingleRootDeepTreeCompactEquivalenceAndSpeed();
}

TEST(UnifiedCluster, UnplaceableCorridorLeavesStalledFrontierUnchanged)
{
  ClusterFixture fixture({100, 10000}, 4U, 24000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.04;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  input.placement.rows.clear();
  fixture.addLoad({18100, 10000}, {.kind = LoadKind::kExistingClockBranch});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads.front(), .children = {}}};
  const icts::clustering::ArrivalFrontier initial{{input.loads.front().arrival_max_ns, 0U}};
  auto frontier = initial;
  TreeLevel level;
  level.cohorts.front().push_back(0U);
  EXPECT_FALSE(AdvanceStalledFrontier(input, *timing, routing, placement, level, frontier, nodes, false));
  EXPECT_EQ(frontier, initial);
  EXPECT_EQ(nodes.size(), initial.size());
  EXPECT_FALSE(ClusterSynthesizer::build(input).summary.success);
}

TEST(UnifiedCluster, LargeDieBuilderCertifiesEveryLoadAfterCompressingTheSharedTrunk)
{
  const Point<int> source{100, 85000};
  ClusterFixture fixture(source, 4U, 180000, 20);
  auto& input = fixture.input;
  input.source.default_port_cap_budget = true;
  input.target_skew_ns = 0.08;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  const icts::Rect<int> wall{36000, 75000, 96000, 105000};
  input.placement.blockages.push_back({.bounds = wall});
  input.obstructions.horizontal_blocked.push_back({wall.get_min_x(), wall.get_min_y(), wall.get_max_x(), wall.get_max_y()});
  input.obstructions.vertical_blocked = input.obstructions.horizontal_blocked;
  for (const auto y : {68000, 68500, 69000}) {
    fixture.addLoad({120000, y}, {.kind = LoadKind::kExistingClockBranch});
  }

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  double separate = 0.0;
  double longest = 0.0;
  for (const auto& load : input.loads) {
    const auto route = routing.measure(source, std::span(&load, 1U));
    ASSERT_TRUE(route);
    longest = std::max(longest, route->wirelength_um);
    separate += route->wirelength_um;
  }
  const auto reach = icts::clustering::RepeaterReachUm(*timing, routing, input.max_slew_ns, longest);
  ASSERT_GT(reach, 0.0);
  EXPECT_LE(std::ranges::max(metrics.depths), std::ceil(longest / std::midpoint(0.0, reach)));
  EXPECT_EQ(metrics.terminal_count, input.loads.size());
  EXPECT_LT(metrics.routed_wirelength_um, separate);
  EXPECT_TRUE(std::ranges::any_of(result.output.inserted_nets, [](const auto& net) { return net->get_loads().size() > 1U; }));
  expectLegalMaterializedTree(input, result, metrics);
}

const auto run_uc_ClosesDistantMacroArrayWithLegalRepeaterHops = []() -> void {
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
};

TEST(UnifiedCluster, ClosesDistantMacroArrayWithLegalRepeaterHops)
{
  run_uc_ClosesDistantMacroArrayWithLegalRepeaterHops();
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

const auto run_uc_PrepareAppliesPerClockSdcTransitionBudgetWhenTighterThanMaxBufTran = []() -> void {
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
  ASSERT_TRUE(tightened->design_slew_ns);
  EXPECT_DOUBLE_EQ(*tightened->design_slew_ns, 0.5);
  ASSERT_EQ(tightened->loads.size(), 1U);
  EXPECT_DOUBLE_EQ(tightened->loads.front().slew_limit_ns, 0.15);

  const auto unconstrained = icts::clustering::ClusterSynthesizer::prepare(wrapper, config, root_net, loads, source_slew, "other", {}, "clk_other", true);
  if (!unconstrained.has_value()) {
    FAIL() << "Expected unconstrained UnifiedCluster input.";
  }
  EXPECT_DOUBLE_EQ(unconstrained->max_slew_ns, 0.5);
  ASSERT_EQ(unconstrained->loads.size(), 1U);
  EXPECT_DOUBLE_EQ(unconstrained->loads.front().slew_limit_ns, 0.15);
};

TEST(UnifiedCluster, PrepareAppliesPerClockSdcTransitionBudgetWhenTighterThanMaxBufTran)
{
  run_uc_PrepareAppliesPerClockSdcTransitionBudgetWhenTighterThanMaxBufTran();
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

TEST(UnifiedCluster, WeakPreservedSourceMovesFirstStageCloserAndChecksInputLimit)
{
  ClusterFixture fixture({20, 40}, 4U);
  fixture.addLoad({300, 40});
  auto& input = fixture.input;
  input.source.liberty = makeMaster(false, 0.2, 10.0).liberty;
  input.source.preserved_cell = true;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.001;
  input.route_rc.resistance_per_um_ohm = 1.0;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  if (!timing)
    return;
  const RouteEstimator routing(input.route_rc, {});
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto far = placement.selectAt(input.loads, input.source.polarity, {280, 40});
  ASSERT_TRUE(far);
  if (!far)
    return;
  std::vector<ClusterNode> nodes(1U);
  nodes.front().load = input.loads.front();
  nodes.push_back({far->load, {0U}, far, 1U});
  ClosedTree tree{{1U}, {}};
  ASSERT_TRUE(icts::clustering::RefreshPlacedTiming(input, routing, nodes, tree));
  const auto before = tree.metrics;
  icts::clustering::BalanceDrivenRootStages(input, routing, placement, nodes, tree);
  EXPECT_LT(tree.metrics.source_wirelength_um, before.source_wirelength_um);
  EXPECT_LT(tree.metrics.source_slew_ns, before.source_slew_ns);
  EXPECT_LT(tree.metrics.arrival_max_ns, before.arrival_max_ns);
  input.loads.front().slew_limit_ns = 0.1;
  ASSERT_TRUE(ClusterSynthesizer::directClosure(input, routing));
  input.source.input_limit_ns = icts::EdgeValues{0.5, 0.5};
  EXPECT_FALSE(ClusterSynthesizer::directClosure(input, routing));
}

TEST(UnifiedCluster, PreservedDriverClosesMultipleReceiversWithoutAForcedLeaf)
{
  ClusterFixture fixture({20, 40}, 4U);
  fixture.addLoad({40, 40});
  fixture.addLoad({60, 40});
  auto& input = fixture.input;
  input.source.liberty = makeMaster().liberty;
  input.source.preserved_cell = true;
  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  EXPECT_TRUE(result.output.inserted_insts.empty());
  EXPECT_EQ(result.output.tree_output.root_input_pins.size(), 2U);
  EXPECT_EQ(metrics.depths, (std::vector<std::size_t>{0U, 0U}));
  const RouteEstimator routing(input.route_rc, {});
  input.root_ignore_fanout = 3U;
  EXPECT_FALSE(ClusterSynthesizer::directClosure(input, routing));
  input.root_ignore_fanout = 0U;
  input.loads.back().slew_limit_ns = 1e-6;
  EXPECT_FALSE(ClusterSynthesizer::directClosure(input, routing));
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

TEST(UnifiedCluster, StrongerDriverCompressionMustReduceDepthWithinTimingAndAreaBudgets)
{
  using icts::clustering::PrefersDepthCompression;
  ClusterSynthMetrics incumbent;
  incumbent.depths = {4U, 5U};
  incumbent.terminal_count = 2U;
  incumbent.buffer_area_um2 = 10.0;
  incumbent.weighted_arrival_sum_ns = 0.70;
  incumbent.arrival_min_ns = 0.32;
  incumbent.arrival_max_ns = 0.38;

  auto candidate = incumbent;
  candidate.depths = {4U, 4U};
  candidate.buffer_area_um2 = 11.0;
  candidate.weighted_arrival_sum_ns = 0.65;
  EXPECT_TRUE(PrefersDepthCompression(candidate, incumbent, 1.0, 0.08));
  EXPECT_FALSE(PrefersDepthCompression(candidate, incumbent, 0.5, 0.08));
  EXPECT_FALSE(PrefersDepthCompression(incumbent, candidate, 1.0, 0.08));

  candidate.arrival_max_ns = 0.39;
  EXPECT_FALSE(PrefersDepthCompression(candidate, incumbent, 1.0, 0.08));
  candidate.arrival_max_ns = 0.38;
  candidate.arrival_min_ns = 0.28;
  EXPECT_FALSE(PrefersDepthCompression(candidate, incumbent, 1.0, 0.08));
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

TEST(CostDrivenKMeansTest, LowerPlaneWallPricesLeavesAndUnpromotedTrunks)
{
  ClusterFixture fixture({175, 120}, 2U);
  auto& input = fixture.input;
  const icts::ClockWireRect wall{60, 190, 350, 210};
  const ClockRouteObstructions access{.vertical_blocked = {wall}, .horizontal_blocked = {wall}};
  for (const int y : {185, 215}) {
    fixture.addLoad({175, y});
    fixture.addLoad({218, y});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const RouteEstimator routing(input.route_rc, {}, access);
  const auto across_wall = [&](std::span<const ClockLoad> loads, bool promoted) {
    AssignmentWork work;
    const auto groups = AssignClockLoads(loads, routing, timing->masters().front(), input.max_fanout, 2U, work, {}, nullptr, true, promoted);
    return std::ranges::any_of(groups, [&](const auto& group) {
      return group.size() == 2U && loads[group[0]].access_geom.point.get_y() != loads[group[1]].access_geom.point.get_y();
    });
  };
  EXPECT_FALSE(across_wall(input.loads, true));
  for (auto& load : input.loads) {
    load.kind = LoadKind::kBuiltBuffer;
  }
  EXPECT_FALSE(across_wall(input.loads, false));
  EXPECT_TRUE(across_wall(input.loads, true));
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

TEST(UnifiedCluster, PlacementCertifiesInteriorInputSlewPeakBeforeSelectingMaster)
{
  ClusterFixture fixture({0, 40}, 4U);
  auto& input = fixture.input;
  auto weak = makeMaster();
  weak.liberty.cell_master = "NON_MONOTONE";
  for (auto& table : weak.liberty.timing_arc.slew_tables) {
    // At either endpoint and at the calibrated fixed point the stage is
    // legal, but the interior 0.1 ns input knot exceeds the hard limit.
    table.values = {0.04, 0.04, 0.04, 0.55, 0.55, 0.55, 0.04, 0.04, 0.04};
  }
  auto strong = makeMaster();
  strong.liberty.cell_master = "STRONG";
  strong.liberty.area_um2 = 2.0;
  input.masters = {weak, strong};
  input.source.cap_limit_pf = 0.015;
  input.source.slew_ns = {0.1, 0.1};
  fixture.addLoad({40, 40});
  fixture.addLoad({80, 40});

  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const auto weak_timing = std::ranges::find(timing->masters(), weak.liberty.cell_master, [](const auto& master) { return master.driver.liberty.cell_master; });
  ASSERT_NE(weak_timing, timing->masters().end());
  const double reference = weak_timing->safe_slew_ns;
  for (const double slew : {0.0, reference, input.max_slew_ns}) {
    const auto response = StageTimingModel::evaluateDriver(weak.liberty, {slew, slew}, 0.02, icts::FastStaAnalysisKind::kLate);
    ASSERT_TRUE(response);
    EXPECT_LE(std::ranges::max(response->worst_slew_ns), input.max_slew_ns);
  }
  const auto peak = weak_timing->worstOutputSlew(0.02);
  ASSERT_TRUE(peak);
  EXPECT_GT(std::ranges::max(*peak), input.max_slew_ns);

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto selected = placement.select(input.loads, Polarity::kNonInverted);
  ASSERT_TRUE(selected);
  EXPECT_EQ(selected->master->driver.liberty.cell_master, strong.liberty.cell_master);

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_FALSE(result.output.propagation_arcs.empty());
  for (const auto& arc : result.output.propagation_arcs) {
    EXPECT_EQ(arc.inst->get_cell_master(), strong.liberty.cell_master);
  }
  expectLegalMaterializedTree(input, result, metrics);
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
  const RouteEstimator primary_only(rc, obstructions);
  const RouteEstimator access_only(rc, pin_access);
  const auto expect_same_route = [](const std::optional<icts::NetParasitics>& selected, const std::optional<icts::NetParasitics>& separate) -> void {
    if (!selected || !separate) {
      FAIL() << "Both routes must be available";
    }
    EXPECT_EQ(selected->wirelength_um, separate->wirelength_um);
    EXPECT_EQ(selected->physical_load_pf, separate->physical_load_pf);
    EXPECT_EQ(selected->timing_load_pf, separate->timing_load_pf);
    EXPECT_EQ(selected->elmore_ns, separate->elmore_ns);
    EXPECT_EQ(selected->loadPf(), separate->loadPf());
  };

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
  expect_same_route(macro_leaf, access_only.measure({472340, 390270}, std::span(&macro_pin, 1U)));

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
  expect_same_route(trunk_route, primary_only.measure({450000, 390000}, std::span(&trunk_load, 1U)));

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
  const auto primary = primary_only.measure({180275, 454200}, std::span(&unpinched_pin, 1U));
  const auto access = access_only.measure({180275, 454200}, std::span(&unpinched_pin, 1U));
  if (!primary || !access) {
    FAIL() << "Both obstruction models must produce the unpinched route";
  }
  const auto total_load = [](const icts::NetParasitics& route) -> double { return std::max(route.physical_load_pf, route.timing_load_pf); };
  expect_same_route(unpinched_leaf, total_load(*access) > total_load(*primary) ? access : primary);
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
    EXPECT_LE(std::ranges::max(open_driver->worst_slew_ns), timing->robustSlewLimit());
    const auto open_child = StageTimingModel::evaluateChild(*open_driver, open_advance->route.elmore_ns.front(), far_trunk.receiver_cell);
    double open_wire_slew = 0.0;
    for (std::size_t edge = 0U; edge < open_child.worst_slew_ns.size(); ++edge) {
      open_wire_slew = std::max(open_wire_slew, open_child.worst_slew_ns[edge] - std::max(open_driver->slew_ns[edge], open_driver->worst_slew_ns[edge]));
    }
    EXPECT_LE(open_wire_slew, icts::RobustTrunkWireSlewLimit(timing->robustSlewLimit()));
    EXPECT_LE(std::ranges::max(open_child.worst_slew_ns), far_trunk.slew_limit_ns);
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

TEST(UnifiedCluster, PacksTrunkFanoutUsingTheSmallestElectricallyLegalMaster)
{
  ClusterFixture fixture({20, 40}, 12U);
  auto& input = fixture.input;
  input.masters = {makeMaster(false, 0.06), makeMaster(false, 0.12), makeMaster(false, 0.2)};
  input.masters[1].liberty.cell_master = "MID";
  input.masters[1].liberty.area_um2 = 2.0;
  input.masters[2].liberty.cell_master = "LARGE";
  input.masters[2].liberty.area_um2 = 3.0;
  for (int x = 30; x < 40; ++x) {
    fixture.addLoad({x, 40}, {.kind = LoadKind::kBuiltBuffer, .sink_weight = 16U});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const RouteEstimator routing(input.route_rc, {});
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  AssignmentWork work;
  const auto result = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
  ASSERT_TRUE(result.has_value());
  ASSERT_EQ(result->size(), 1U);
  const auto& trunk = result->front();
  ASSERT_TRUE(trunk.driver.has_value());
  EXPECT_EQ(trunk.members.size(), input.loads.size());
  EXPECT_EQ(trunk.driver->master->driver.liberty.cell_master, "MID");
  EXPECT_LE(trunk.driver->route.loadPf(), trunk.driver->master->hard_cap_pf);
}

TEST(UnifiedCluster, ShallowerClosureWinsWhenItAlsoReducesLatestArrival)
{
  icts::clustering::ClosedTree deep;
  deep.metrics.depths = {5U, 6U};
  deep.metrics.arrival_min_ns = 0.25;
  deep.metrics.arrival_max_ns = 0.30;
  auto shallow = deep;
  shallow.metrics.depths = {4U, 5U};
  shallow.metrics.arrival_min_ns = 0.15;
  shallow.metrics.arrival_max_ns = 0.28;
  EXPECT_TRUE(BetterClosure(shallow, deep, 0.08, true));
  EXPECT_FALSE(BetterClosure(deep, shallow, 0.08, true));
}

TEST(UnifiedCluster, ShallowerClosureMustPreserveLatestArrival)
{
  icts::clustering::ClosedTree deep;
  deep.metrics.depths = {4U, 5U};
  deep.metrics.arrival_min_ns = 0.10;
  deep.metrics.arrival_max_ns = 0.30;
  auto shallow = deep;
  shallow.metrics.depths = {3U, 4U};
  shallow.metrics.arrival_min_ns = 0.14;
  shallow.metrics.arrival_max_ns = 0.30;
  EXPECT_TRUE(BetterClosure(shallow, deep, 0.08, true, 0.05));
  shallow.metrics.arrival_max_ns = 0.36;
  EXPECT_FALSE(BetterClosure(shallow, deep, 0.08, true, 0.05));
}

TEST(UnifiedCluster, ClosesNarrowFrontierWithThreeParallelTrunksInOneLevel)
{
  ClusterFixture fixture({30, 40}, 6U);
  auto& input = fixture.input;
  input.root_ignore_fanout = 3U;
  input.source.cap_limit_pf = 0.05;
  input.masters.front().liberty.output_cap_limit_pf = 0.025;
  for (const int x : {30, 40, 130, 140, 230, 240}) {
    fixture.addLoad({x, 40});
    fixture.addLoad({x, 50});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  LoadGroup frontier;
  for (std::size_t index = 0U; index < input.loads.size(); index += 2U) {
    const auto driver = placement.select(std::span(input.loads).subspan(index, 2U), input.source.polarity);
    ASSERT_TRUE(driver);
    frontier.push_back(nodes.size());
    nodes.push_back({driver->load, {index, index + 1U}, driver, 1U});
  }
  AssignmentWork work;
  auto tight_nodes = nodes;
  auto tight_source = input;
  tight_source.source.cap_limit_pf = 0.029;
  EXPECT_FALSE(CloseTree(tight_source, routing, placement, *timing, tight_nodes, frontier, work));

  const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  ASSERT_TRUE(closed);
  if (!closed)
    return;
  EXPECT_EQ(closed->candidate_kind, "narrow_partition");
  EXPECT_EQ(closed->metrics.depths, std::vector<std::size_t>(input.loads.size(), 2U));
  ASSERT_EQ(closed->roots.size(), 3U);
  std::vector<ClockLoad> entries;
  for (const auto id : closed->roots) {
    const auto& node_driver = nodes[id].driver;
    ASSERT_TRUE(node_driver);
    if (!node_driver)
      continue;
    const auto& driver = node_driver.value();
    EXPECT_EQ(nodes[id].children.size(), 2U);
    EXPECT_LE(driver.route.loadPf(), driver.master->hard_cap_pf);
    entries.push_back(nodes[id].load);
  }
  const auto source = routing.measure(input.source.point, entries);
  ASSERT_TRUE(source);
  if (!source)
    return;
  EXPECT_LE(source->loadPf(), input.source.cap_limit_pf);
}

TEST(UnifiedCluster, PromotedTrunkClosureKeepsTheDeepestReceiverOnTheSource)
{
  ClusterFixture fixture({10, 40}, 4U, 1200);
  auto& input = fixture.input;
  input.source.default_port_cap_budget = true;
  input.source.cap_limit_pf = 0.10;
  input.route_rc.resistance_per_um_ohm = 0.1;
  input.route_rc.capacitance_per_um_pf = 0.002;
  input.route_rc.timing_capacitance_per_um_pf = 0.002;
  const icts::ClockRouteObstructions pin_access{.vertical_blocked = {{450, 75, 550, 175}}};
  const RouteEstimator routing(input.route_rc, {}, pin_access);
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  if (!timing)
    return;
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns, {}, DriverPlacement::TrunkAnchors::kSourceFacing,
                                  nullptr, DriverPlacement::ExteriorPull::kBoundedLeavesAndTrunks, true, DriverPlacement::TrunkAccess::kPromotedPartition);
  std::vector<ClusterNode> nodes;
  for (const auto& [x, levels] : std::array{std::pair{170, 5}, std::pair{650, 4}, std::pair{820, 4}}) {
    fixture.addLoad({x, 40});
    for (int level = 1; level <= levels; ++level)
      for (const int offset : {-4, 4, 8})
        fixture.addLoad({x + offset, 40 + 10 * level});
  }
  for (const auto& load : input.loads)
    nodes.emplace_back().load = load;
  LoadGroup frontier;
  std::size_t terminal = 0U;
  for (const auto& [x, levels] : std::array{std::pair{170, 5U}, std::pair{650, 4U}, std::pair{820, 4U}}) {
    auto child = terminal++;
    for (std::size_t level = 1; level <= levels; ++level) {
      const auto y = 40 + 10 * static_cast<int>(level);
      LoadGroup children{child, terminal, terminal + 1U, terminal + 2U};
      terminal += 3U;
      std::vector<ClockLoad> loads;
      for (const auto id : children)
        loads.push_back(nodes[id].load);
      auto driver = placement.selectAt(loads, Polarity::kNonInverted, {x, y});
      ASSERT_TRUE(driver);
      const auto parent = nodes.size();
      nodes.push_back({driver->load, std::move(children), std::move(driver), level});
      child = parent;
    }
    frontier.push_back(child);
  }
  AssignmentWork work;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  ASSERT_TRUE(closed);
  if (!closed)
    return;
  EXPECT_EQ(std::ranges::max(closed->metrics.depths), 5U);
  EXPECT_LE(closed->metrics.source_load_pf, input.source.cap_limit_pf);
  EXPECT_EQ(closed->metrics.terminal_count, input.loads.size());

  const DriverPlacement recovery(*timing, routing, input.placement, input.source.point, input.max_slew_ns, {}, DriverPlacement::TrunkAnchors::kSourceFacing,
                                 nullptr, DriverPlacement::ExteriorPull::kUnrestricted, true, DriverPlacement::TrunkAccess::kPromotedReach);
  auto recovered = CloseTree(input, routing, recovery, *timing, nodes, frontier, work);
  ASSERT_TRUE(recovered);
  if (!recovered)
    return;
  const auto attainable_depth = std::ranges::max(frontier, {}, [&](auto id) { return nodes[id].height; });
  const auto exterior_bound = icts::clustering::TrunkExtensionDbu(nodes, closed->roots);
  icts::clustering::CompactClosedTree(input, routing, recovery, *timing, nodes, *recovered);
  EXPECT_EQ(std::ranges::max(recovered->metrics.depths), nodes[attainable_depth].height);
  EXPECT_LE(icts::clustering::TrunkExtensionDbu(nodes, recovered->roots), exterior_bound);
  EXPECT_LE(recovered->metrics.source_load_pf, input.source.cap_limit_pf);
}

TEST(UnifiedCluster, PromotedTrunkCompactionSharesParallelEntries)
{
  ClusterFixture fixture({10, 40}, 4U, 800);
  auto& input = fixture.input;
  input.source.default_port_cap_budget = true;
  input.route_rc.resistance_per_um_ohm = 0.5;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  fixture.addLoad({610, 40});
  fixture.addLoad({620, 40});
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns, {}, DriverPlacement::TrunkAnchors::kSourceFacing,
                                  nullptr, DriverPlacement::ExteriorPull::kUnrestricted, true, DriverPlacement::TrunkAccess::kPromotedReach);
  std::vector<ClusterNode> nodes{{.load = input.loads[0]}, {.load = input.loads[1]}};
  const auto append = [&](std::size_t child, const Point<int>& position) {
    auto driver = placement.selectRobustAt(std::span(&nodes[child].load, 1U), input.source.polarity, position);
    EXPECT_TRUE(driver);
    if (driver) {
      const auto height = nodes[child].height + 1U;
      nodes.push_back({driver->load, {child}, std::move(driver), height});
    }
    return nodes.size() - 1U;
  };
  const auto first_hub = append(0U, {609, 40});
  const auto second_hub = append(1U, {619, 40});
  const auto first = append(first_hub, {25, 40});
  const auto second = append(second_hub, {35, 40});
  ASSERT_EQ(nodes.size(), 6U);
  ClosedTree tree{.roots = {first, second}};
  const auto initial = icts::clustering::CertifyRadialTree(input, routing, placement, *timing, nodes, tree.roots);
  ASSERT_TRUE(initial);
  tree.metrics = *initial;
  const auto exterior = icts::clustering::TrunkExtensionDbu(nodes, tree.roots);

  icts::clustering::CompactPromotedTrunks(input, routing, placement, nodes, tree);

  ASSERT_EQ(tree.roots.size(), 1U);
  EXPECT_EQ(nodes[tree.roots.front()].children, (LoadGroup{first_hub, second_hub}));
  EXPECT_EQ(tree.metrics.depths, initial->depths);
  EXPECT_LT(tree.metrics.buffer_area_um2, initial->buffer_area_um2);
  EXPECT_LT(tree.metrics.routed_wirelength_um, initial->routed_wirelength_um);
  EXPECT_LT(icts::clustering::TrunkExtensionDbu(nodes, tree.roots), exterior);
  EXPECT_LE(tree.metrics.source_load_pf, input.source.cap_limit_pf);
}

TEST(UnifiedCluster, PromotedTrunkCompactionUsesOnlyAvailableSourceHeadroom)
{
  ClusterFixture fixture({10, 40}, 4U, 800);
  auto& input = fixture.input;
  input.source.default_port_cap_budget = true;
  input.source.cap_limit_pf = 0.05;
  input.route_rc.resistance_per_um_ohm = 0.5;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  fixture.addLoad({610, 40});
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns, {}, DriverPlacement::TrunkAnchors::kSourceFacing,
                                  nullptr, DriverPlacement::ExteriorPull::kUnrestricted, true, DriverPlacement::TrunkAccess::kPromotedReach);
  auto hub = placement.selectRobustAt(input.loads, input.source.polarity, {609, 40});
  ASSERT_TRUE(hub);
  auto entry = placement.selectRobustAt(std::span(&hub->load, 1U), input.source.polarity, {25, 40});
  ASSERT_TRUE(entry);
  std::vector<ClusterNode> nodes{{.load = input.loads.front()}, {hub->load, {0U}, hub, 1U}, {entry->load, {1U}, entry, 2U}};
  ClosedTree tree{.roots = {2U}};
  const auto initial = icts::clustering::CertifyRadialTree(input, routing, placement, *timing, nodes, tree.roots);
  ASSERT_TRUE(initial);
  tree.metrics = *initial;
  const auto exterior = icts::clustering::TrunkExtensionDbu(nodes, tree.roots);

  icts::clustering::CompactPromotedTrunks(input, routing, placement, nodes, tree);

  EXPECT_EQ(tree.roots, (LoadGroup{2U}));
  EXPECT_EQ(nodes[2U].children, (LoadGroup{1U}));
  EXPECT_EQ(tree.metrics.depths, initial->depths);
  EXPECT_GT(tree.metrics.source_load_pf, initial->source_load_pf);
  EXPECT_LE(tree.metrics.source_load_pf, input.source.cap_limit_pf);
  EXPECT_LT(icts::clustering::TrunkExtensionDbu(nodes, tree.roots), exterior);
  EXPECT_LE(tree.metrics.weighted_arrival_sum_ns, initial->weighted_arrival_sum_ns);
}

TEST(UnifiedCluster, SingleSourceEntryBalancesMoreBranchesThanItsDepth)
{
  ClusterFixture fixture({10, 40}, 32U, 1200);
  auto& input = fixture.input;
  input.masters = {makeMaster(false, 0.5)};
  input.max_cap_pf = 0.5;
  input.source.liberty = makeMaster().liberty;
  input.root_ignore_fanout = 31U;
  input.target_skew_ns = 0.03;
  const ClockRouteObstructions access{.vertical_blocked = {{900, 400, 950, 500}}};
  const RouteEstimator routing(input.route_rc, {}, access);
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  const auto append = [&](LoadGroup children, Point<int> point) -> std::optional<std::size_t> {
    std::vector<ClockLoad> loads;
    std::size_t height = 0U;
    for (const auto child : children) {
      loads.push_back(nodes[child].load);
      height = std::max(height, nodes[child].height);
    }
    auto driver = placement.selectAt(loads, Polarity::kNonInverted, point, true);
    if (!driver) {
      return std::nullopt;
    }
    const auto id = nodes.size();
    nodes.push_back({driver->load, std::move(children), std::move(driver), height + 1U});
    return id;
  };
  constexpr int early_count = 6;
  constexpr int groups = 16;
  constexpr int leaves_per_group = 20;
  const auto anchor_at = [](int group) { return Point<int>{180 + group % 4 * 150, 160 + group / 4 * 120}; };
  for (int index = 0; index < early_count; ++index) {
    fixture.addLoad({73 + index * 2, 40});
  }
  for (int group = 0; group < groups; ++group) {
    for (int index = 0; index < leaves_per_group; ++index) {
      fixture.addLoad(anchor_at(group) + Point<int>{11 + index % 10 * 8, index / 10 * 10});
    }
  }
  for (const auto& load : input.loads) {
    nodes.emplace_back().load = load;
  }
  const auto leaf = [&](std::size_t terminal) { return append({terminal}, input.loads[terminal].access_geom.point - Point<int>{3, 0}); };
  LoadGroup branches;
  std::size_t terminal = 0U;
  for (int index = 0; index < early_count; ++index) {
    const auto early = leaf(terminal++);
    ASSERT_TRUE(early);
    branches.push_back(*early);
  }
  for (int group = 0; group < groups; ++group) {
    LoadGroup leaves;
    for (int index = 0; index < leaves_per_group; ++index) {
      const auto child = leaf(terminal++);
      ASSERT_TRUE(child);
      leaves.push_back(*child);
    }
    const auto trunk = append(std::move(leaves), anchor_at(group));
    ASSERT_TRUE(trunk);
    branches.push_back(*trunk);
  }
  const auto root = append(std::move(branches), {60, 40});
  ASSERT_TRUE(root);
  AssignmentWork work;
  auto closed = CloseTree(input, routing, placement, *timing, nodes, {*root}, work);
  ASSERT_TRUE(closed);
  ASSERT_EQ(closed->roots.size(), 1U);
  ASSERT_EQ(std::ranges::count(closed->metrics.depths, 2U), early_count);
  const auto initial = closed->metrics;

  icts::clustering::BalanceDrivenRootStages(input, routing, placement, nodes, *closed);

  EXPECT_EQ(closed->roots.size(), 1U);
  EXPECT_EQ(std::ranges::count(closed->metrics.depths, 3U), input.loads.size());
  EXPECT_LT(closed->metrics.skewNs(), initial.skewNs());
  EXPECT_LE(closed->metrics.buffer_area_um2, initial.buffer_area_um2 * 1.02);
  const auto result = MaterializeTree(input, nodes, closed->roots);
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, result, closed->metrics));
}

TEST(UnifiedCluster, ContractsBothDeepestSpinesWithoutAddingSourceFanout)
{
  ClusterFixture fixture({10, 40}, 4U);
  auto& input = fixture.input;
  input.root_ignore_fanout = 3U;
  input.target_skew_ns = 0.2;
  for (const int x : {70, 88, 110, 128}) {
    fixture.addLoad({x, 40});
  }
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads) {
    nodes.emplace_back().load = load;
  }
  const auto append = [&](LoadGroup children, int x) -> std::optional<std::size_t> {
    std::vector<ClockLoad> loads;
    std::size_t height = 0U;
    for (const auto child : children) {
      loads.push_back(nodes[child].load);
      height = std::max(height, nodes[child].height);
    }
    auto driver = placement.selectAt(loads, input.source.polarity, {x, 40});
    if (!driver) {
      return std::nullopt;
    }
    const auto id = nodes.size();
    nodes.push_back({driver->load, std::move(children), std::move(driver), height + 1U});
    return id;
  };
  const auto first = append({0U, 1U}, 70);
  const auto second = append({2U, 3U}, 110);
  ASSERT_TRUE(first && second);
  const auto first_trunk = append({*first}, 62);
  const auto second_trunk = append({*second}, 102);
  ASSERT_TRUE(first_trunk && second_trunk);
  const auto shared = append({*first_trunk, *second_trunk}, 50);
  ASSERT_TRUE(shared);
  AssignmentWork work;
  auto closed = CloseTree(input, routing, placement, *timing, nodes, {*shared}, work);
  ASSERT_TRUE(closed);
  ASSERT_EQ(closed->metrics.depths, LoadGroup(4U, 3U));

  icts::clustering::ContractTreeDepth(input, routing, placement, *timing, nodes, *closed);

  EXPECT_EQ(closed->metrics.depths, LoadGroup(4U, 2U));
  EXPECT_EQ(closed->roots.size(), 1U);
  EXPECT_EQ(closed->metrics.terminal_count, input.loads.size());
  const auto result = MaterializeTree(input, nodes, closed->roots);
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, result, closed->metrics));
}

TEST(UnifiedCluster, PricesContractionWireAndExteriorReachIndependently)
{
  using icts::clustering::ContractionRouteReserve;
  const ContractionRouteReserve joint{.wire_um = 100.0};
  const ContractionRouteReserve independent{.wire_um = 300.0, .exterior_um = 40.0};

  EXPECT_FALSE(joint.permits(180.0, 30.0));
  EXPECT_TRUE(independent.permits(180.0, 30.0));
  EXPECT_TRUE(independent.permits(300.0, 40.0));
  EXPECT_FALSE(independent.permits(-100.0, 41.0));
  EXPECT_FALSE(independent.permits(301.0, -100.0));
}

TEST(UnifiedCluster, CompletesDepthContractionAcrossProvisionalSourceDelay)
{
  ClusterFixture fixture({100, 40}, 4U);
  auto& input = fixture.input;
  input.target_skew_ns = 0.2;
  input.masters = {makeMaster(false, 0.06), makeMaster()};
  auto& repeater = input.masters.front().liberty;
  auto& receiver = input.masters.back().liberty;
  receiver.cell_master = "receiver";
  receiver.area_um2 = 2.0;
  receiver.input_cap_pf = 0.055;
  for (auto& table : repeater.timing_arc.delay_tables) {
    table.values.assign(table.values.size(), 0.15);
  }
  for (auto& table : receiver.timing_arc.delay_tables) {
    table.values.assign(table.values.size(), 0.03);
  }
  input.source.liberty = makeMaster().liberty;
  for (auto& table : input.source.liberty->timing_arc.delay_tables) {
    table.axes[1].values = {0.0, 0.02, 0.065, 0.2};
    table.values = {0.02, 0.02, 0.14, 0.14, 0.02, 0.02, 0.14, 0.14, 0.02, 0.02, 0.14, 0.14};
  }
  for (const int x : {20, 34, 166, 180}) {
    fixture.addLoad({x, 40});
    input.loads.back().pin_cap_pf = 0.04;
  }
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads) {
    nodes.emplace_back().load = load;
  }
  const auto append = [&](LoadGroup children, int x, const FastStaLibertyCell& cell) -> std::size_t {
    LoadGroup::value_type height = 0U;
    std::vector<ClockLoad> loads;
    for (const auto child : children) {
      height = std::max(height, nodes[child].height);
      loads.push_back(nodes[child].load);
    }
    const auto master
        = std::ranges::find(timing->masters(), cell.cell_master, [](const MasterTiming& candidate) { return candidate.driver.liberty.cell_master; });
    if (master == timing->masters().end()) {
      return nodes.size();
    }
    auto driver = placement.selectAt(loads, input.source.polarity, {x, 40});
    if (!driver || driver->master != &*master) {
      return nodes.size();
    }
    nodes.push_back({driver->load, std::move(children), std::move(driver), height + 1U});
    return nodes.size() - 1U;
  };
  const auto left_leaf = append({0U, 1U}, 30, receiver);
  ASSERT_LT(left_leaf, nodes.size());
  const auto right_leaf = append({2U, 3U}, 170, receiver);
  ASSERT_LT(right_leaf, nodes.size());
  const auto left = append({left_leaf}, 60, repeater);
  ASSERT_LT(left, nodes.size());
  const auto right = append({right_leaf}, 140, repeater);
  ASSERT_LT(right, nodes.size());
  LoadGroup roots{left, right};
  const auto certified = icts::clustering::CertifyRadialTree(input, routing, placement, *timing, nodes, roots);
  ASSERT_TRUE(certified);
  ASSERT_EQ(certified->depths, LoadGroup(4U, 2U));
  ClosedTree closed{.roots = roots, .metrics = *certified};
  const auto& before = *certified;
  const std::array partial_loads{nodes[left_leaf].load, nodes[right].load};
  const auto partial = routing.measure(input.source.point, partial_loads);
  ASSERT_TRUE(partial);
  if (!partial)
    return;
  ASSERT_LE(partial->loadPf(), input.source.cap_limit_pf);
  const auto source = StageTimingModel::evaluateDriver(*input.source.liberty, input.source.slew_ns, partial->timing_load_pf, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(source);
  // The untouched spine has constant cell delays, so this increase at its
  // source raises its provisional arrival by the same amount.
  ASSERT_GT(std::ranges::max(source->delay_ns) - before.source_cell_delay_max_ns, timing->stageDelay());

  auto constrained = input;
  constrained.source.cap_limit_pf = 0.09;
  ASSERT_LE(partial->loadPf(), constrained.source.cap_limit_pf);
  auto constrained_nodes = nodes;
  auto unchanged = closed;
  icts::clustering::ContractTreeDepth(constrained, routing, placement, *timing, constrained_nodes, unchanged);
  EXPECT_EQ(unchanged.roots, closed.roots);
  EXPECT_EQ(unchanged.metrics.depths, before.depths);
  EXPECT_EQ(constrained_nodes.size(), nodes.size());

  icts::clustering::ContractTreeDepth(input, routing, placement, *timing, nodes, closed);
  EXPECT_EQ(closed.metrics.depths, LoadGroup(4U, 1U));
  EXPECT_LT(closed.metrics.arrival_max_ns, before.arrival_max_ns);
  EXPECT_LE(closed.metrics.routed_wirelength_um, before.routed_wirelength_um);
  EXPECT_LE(closed.metrics.source_load_pf, input.source.cap_limit_pf);
  const auto result = MaterializeTree(input, nodes, closed.roots);
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, result, closed.metrics));
}

TEST(UnifiedCluster, TrunkAndLeafSelectionRetainCompactDriversWithHighSinkWeight)
{
  ClusterFixture fixture({0, 40}, 12U);
  auto strong = makeMaster(false, 0.2, 0.5);
  strong.liberty.cell_master = "STRONG";
  strong.liberty.area_um2 = 2.0;
  fixture.input.masters.push_back(strong);
  fixture.addLoad({20, 40});
  fixture.addLoad({24, 40});
  for (auto& load : fixture.input.loads) {
    load.sink_weight = 16U;
  }
  const auto timing = StageTimingModel::calibrate(fixture.input.masters, fixture.input.route_rc, fixture.input.max_cap_pf, fixture.input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const RouteEstimator routing(fixture.input.route_rc, {});
  const DriverPlacement placement(*timing, routing, fixture.input.placement, fixture.input.source.point, fixture.input.max_slew_ns);
  const auto leaf = placement.select(fixture.input.loads, Polarity::kNonInverted);
  ASSERT_TRUE(leaf.has_value());
  EXPECT_EQ(leaf->master->driver.liberty.cell_master, "TESTBUF");
  for (auto& load : fixture.input.loads) {
    load.kind = LoadKind::kBuiltBuffer;
    load.receiver_cell = &timing->masters().front().driver.liberty;
  }
  const auto trunk = placement.select(fixture.input.loads, Polarity::kNonInverted);
  ASSERT_TRUE(trunk.has_value());
  EXPECT_EQ(trunk->master->driver.liberty.cell_master, "TESTBUF");
  EXPECT_EQ(trunk->load.sink_weight, 32U);
  EXPECT_LE(trunk->route.loadPf(), trunk->master->hard_cap_pf);
}

TEST(UnifiedCluster, UpperTrunkStrengthClosesWithOneFewerStage)
{
  ClusterFixture fixture({100, 40}, 8U);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.017;
  input.route_rc.resistance_per_um_ohm = 2.0;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  input.masters.front() = makeMaster(false, 0.045);
  for (const int x : {80, 92, 108, 120}) {
    fixture.addLoad({x, 40}, {.kind = LoadKind::kExistingClockBranch});
    input.loads.back().pin_cap_pf = 0.02;
  }
  ClusterSynthMetrics weak_metrics;
  const auto weak_tree = ClusterSynthesizer::build(input, &weak_metrics);
  ASSERT_TRUE(weak_tree.summary.success) << weak_tree.summary.failure_reason;
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, weak_tree, weak_metrics));

  auto strong = makeMaster(false, 0.15, 0.4);
  strong.liberty.cell_master = "DENSE_TRUNK";
  strong.liberty.area_um2 = 1.6;
  input.masters.push_back(std::move(strong));
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  auto built_loads = input.loads;
  for (auto& load : built_loads) {
    load.kind = LoadKind::kBuiltBuffer;
    load.receiver_cell = &timing->masters().front().driver.liberty;
  }
  const auto upper = placement.selectDepthDriver(built_loads, Polarity::kNonInverted);
  ASSERT_TRUE(upper);
  EXPECT_EQ(upper->master->driver.liberty.cell_master, "DENSE_TRUNK");
  EXPECT_LE(upper->route.loadPf(), upper->master->hard_cap_pf);

  ClusterSynthMetrics strong_metrics;
  const auto strong_tree = ClusterSynthesizer::build(input, &strong_metrics);
  ASSERT_TRUE(strong_tree.summary.success) << strong_tree.summary.failure_reason;
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, strong_tree, strong_metrics));
  EXPECT_EQ(std::ranges::max(strong_metrics.depths) + 1U, std::ranges::max(weak_metrics.depths));
  EXPECT_EQ(std::ranges::max(strong_metrics.depths), 1U);
  ASSERT_EQ(strong_tree.output.propagation_arcs.size(), 1U);
  const auto& arc = strong_tree.output.propagation_arcs.front();
  EXPECT_EQ(arc.inst->get_cell_master(), "DENSE_TRUNK");
  const auto route = routing.measure(arc.output_pin->get_location(), input.loads);
  ASSERT_TRUE(route);
  if (!route)
    return;
  EXPECT_LE(route->loadPf(), input.masters.back().liberty.output_cap_limit_pf);
  EXPECT_GT(route->loadPf(), input.masters.front().liberty.output_cap_limit_pf);
}

TEST(UnifiedCluster, RadialTargetAccountsForSourceFanoutAndElectricalReach)
{
  ClusterFixture fixture({0, 40}, 4U, 1300);
  auto& input = fixture.input;
  input.root_ignore_fanout = 2U;
  input.source.cap_limit_pf = 0.06;
  input.route_rc.capacitance_per_um_pf = 0.006;
  input.route_rc.timing_capacitance_per_um_pf = 0.006;
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  std::vector<ClusterNode> nodes;
  for (int x = 200; x < 209; ++x) {
    fixture.addLoad({x, 40}, {.kind = LoadKind::kExistingClockBranch});
    nodes.emplace_back().load = input.loads.back();
  }
  LoadGroup frontier(nodes.size());
  std::iota(frontier.begin(), frontier.end(), 0U);
  EXPECT_EQ(icts::clustering::TargetRadialDepth(input, *timing, routing, nodes, frontier), 2U);
  nodes.back().load.access_geom.point = {1100, 40};
  EXPECT_EQ(icts::clustering::TargetRadialDepth(input, *timing, routing, nodes, frontier), 3U);
}

TEST(UnifiedCluster, RadialAdvancePaysForBranchPinsAndLocalWire)
{
  ClusterFixture fixture({0, 40}, 8U, 1300);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const auto reach = [&](std::size_t fanout, double span_dbu) {
    return icts::clustering::LoadedRadialAdvanceUm(*timing, routing, input.max_slew_ns, 1000.0,
                                                   static_cast<double>(fanout) * timing->masters().front().driver.liberty.input_cap_pf, span_dbu);
  };
  EXPECT_GT(reach(4U, 50.0), 0.0);
  EXPECT_GT(reach(1U, 0.0), reach(4U, 0.0));
  EXPECT_GT(reach(4U, 0.0), reach(4U, 50.0));
}

TEST(UnifiedCluster, UpperMergePrefersClearAnchorAtTheSameStageCount)
{
  ClusterFixture fixture({8, 10}, 4U);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  const ClockRouteObstructions access{.vertical_blocked = {{49, 43, 64, 62}}, .horizontal_blocked = {{49, 43, 64, 62}}};
  const RouteEstimator routing(input.route_rc, {}, access);
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto load = [&](Point<int> point) {
    return ClockLoad{.kind = LoadKind::kBuiltBuffer,
                     .access_geom = {.point = point},
                     .pin_cap_pf = timing->masters().front().driver.liberty.input_cap_pf,
                     .slew_limit_ns = input.max_slew_ns,
                     .receiver_cell = &timing->masters().front().driver.liberty};
  };
  const std::array loads{load({35, 90}), load({90, 30}), load({95, 80})};
  const auto crossing = placement.selectMergeAt(loads, Polarity::kNonInverted, {35, 30});
  ASSERT_TRUE(crossing);
  EXPECT_GT(routing.trunkPinAccessCrossingUm(crossing->output, loads), 0.0);
  EXPECT_DOUBLE_EQ(routing.pinAccessCrossingUm({20, 50}, {80, 50}), 1.5);
  const auto clear = placement.selectMerge(loads, Polarity::kNonInverted);
  ASSERT_TRUE(clear);
  EXPECT_EQ(clear->master, crossing->master);
  EXPECT_DOUBLE_EQ(routing.trunkPinAccessCrossingUm(clear->output, loads), 0.0);
  EXPECT_LE(clear->route.loadPf(), clear->master->hard_cap_pf);
}

TEST(UnifiedCluster, TrunkReachRetainsOrthogonalBypassThroughADirectionalSlit)
{
  const ClockRouteObstructions access{.vertical_blocked = {{40, 40, 60, 60}}, .horizontal_blocked = {{40, 40, 60, 60}}};
  const ClockRouteObstructions capacity{.vertical_blocked = access.vertical_blocked};
  const RouteEstimator routing({.dbu_per_um = 10}, capacity, access);
  const Point<int> west{30, 50};
  const Point<int> east{70, 50};
  const Point<int> south{50, 30};
  const Point<int> north{50, 70};

  EXPECT_TRUE(routing.blocksPinAccessMove(west, east));
  EXPECT_FALSE(routing.blocksTrunkAccessMove(west, east));
  EXPECT_FALSE(routing.blocksTrunkAccessMove(east, west));
  EXPECT_DOUBLE_EQ(routing.distance(west, east), 40.0);
  EXPECT_TRUE(routing.blocksTrunkAccessMove(south, north));
  EXPECT_GT(routing.distance(south, north), 40.0);
  EXPECT_TRUE(routing.blocksTrunkAccessMove(south, {50, 50}));
  EXPECT_EQ(routing.trunkAccessTarget(south, {55, 70}), (Point<int>{55, 30}));
  EXPECT_EQ(routing.trunkAccessTarget(west, east), east);
}

TEST(UnifiedCluster, RadialDeficitPullClosesTheFifthTierWithoutExtendingAnInReachTrunk)
{
  ClusterFixture fixture({0, 40}, 4U, 600);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.03;
  input.route_rc.capacitance_per_um_pf = 0.006;
  input.route_rc.timing_capacitance_per_um_pf = 0.006;
  const ClockRouteObstructions access{.vertical_blocked = {{220, 100, 260, 180}}};
  const RouteEstimator routing(input.route_rc, {}, access);
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto& master = timing->masters().front();
  const auto load = [&](int x) {
    return ClockLoad{.kind = LoadKind::kBuiltBuffer,
                     .access_geom = {.point = {x, 40}},
                     .pin_cap_pf = master.driver.liberty.input_cap_pf,
                     .slew_limit_ns = input.max_slew_ns,
                     .receiver_cell = &master.driver.liberty};
  };
  const std::array far{load(409), load(423)};
  const std::array near{load(215), load(229)};
  const auto far_driver = placement.selectMergeAt(far, Polarity::kNonInverted, far.front().access_geom.point);
  const auto near_driver = placement.selectMergeAt(near, Polarity::kNonInverted, near.front().access_geom.point);
  ASSERT_TRUE(far_driver);
  ASSERT_TRUE(near_driver);
  const double wire_rate = routing.minWireCapPerUm() / input.route_rc.dbu_per_um;
  const double reach = (input.source.cap_limit_pf + master.hard_cap_pf - 2.0 * master.driver.liberty.input_cap_pf) / wire_rate;
  const auto deficit
      = [&](const DriverChoice& driver) { return std::max(0.0, icts::ManhattanDbu(input.source.point, driver.load.access_geom.point) - std::floor(reach)); };
  const auto pull = [&](const DriverChoice& driver, std::span<const ClockLoad> receivers) {
    return placement.pullTrunkTowardSource(driver, receivers, input.target_skew_ns, 1.0, DriverPlacement::TrunkPull::kRadialDeficit, deficit(driver));
  };
  std::array<ClusterNode, 2U> frontier{{{near_driver->load, {}, near_driver, 4U}, {far_driver->load, {}, far_driver, 4U}}};
  const LoadGroup roots{0U, 1U};
  EXPECT_EQ(icts::clustering::TargetRadialDepth(input, *timing, routing, frontier, roots), 6U);
  EXPECT_DOUBLE_EQ(deficit(*near_driver), 0.0);
  EXPECT_FALSE(pull(*near_driver, near));
  const auto moved = pull(*far_driver, far);
  ASSERT_TRUE(moved);
  EXPECT_LE(icts::ManhattanDbu(far_driver->output, moved->output), deficit(*far_driver));
  EXPECT_LE(icts::ManhattanDbu(input.source.point, moved->load.access_geom.point), reach);
  EXPECT_LE(moved->route.loadPf(), master.hard_cap_pf);
  frontier[1].load = moved->load;
  EXPECT_EQ(icts::clustering::TargetRadialDepth(input, *timing, routing, frontier, roots), 5U);
}

TEST(UnifiedCluster, RadialPlanPullsSectorDriversInsideSourceReach)
{
  ClusterFixture fixture({0, 40}, 4U);
  auto& input = fixture.input;
  input.root_ignore_fanout = 2U;
  input.source.cap_limit_pf = 0.06;
  input.route_rc.resistance_per_um_ohm = 0.1;
  input.route_rc.capacitance_per_um_pf = 0.006;
  input.route_rc.timing_capacitance_per_um_pf = 0.006;
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  if (!timing)
    return;
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (auto p : {Point<int>{210, 30}, {214, 30}, {218, 30}, {210, 50}, {214, 50}, {218, 50}}) {
    fixture.addLoad(p, {.kind = LoadKind::kExistingClockBranch});
    nodes.emplace_back().load = input.loads.back();
  }
  const LoadGroup frontier{0U, 1U, 2U, 3U, 4U, 5U};
  EXPECT_FALSE(icts::clustering::PlanRadialTree(input, *timing, routing, placement, nodes, frontier, 0U));
  const auto plan = icts::clustering::PlanRadialTree(input, *timing, routing, placement, nodes, frontier, 1U);
  ASSERT_TRUE(plan);
  if (!plan)
    return;
  EXPECT_EQ(plan->tree.roots.size(), 2U);
  EXPECT_EQ(plan->tree.metrics.depths, (LoadGroup{1U, 1U, 1U, 1U, 1U, 1U}));
  for (const auto id : plan->tree.roots) {
    const auto& node_driver = plan->nodes[id].driver;
    ASSERT_TRUE(node_driver);
    if (!node_driver)
      continue;
    EXPECT_LT(node_driver->output.get_x(), 100);
    EXPECT_LE(node_driver->route.loadPf(), input.max_cap_pf);
  }
  std::vector<ClockLoad> entries;
  for (const auto id : plan->tree.roots)
    entries.push_back(plan->nodes[id].load);
  const auto route = routing.measure(input.source.point, entries, input.source.pin_layers);
  ASSERT_TRUE(route);
  if (!route)
    return;
  EXPECT_LE(route->loadPf(), input.source.cap_limit_pf);
  for (auto& entry : entries)
    entry.access_geom.point = {entry.access_geom.point.get_x() + 100, entry.access_geom.point.get_y()};
  const auto less_pull = routing.measure(input.source.point, entries, input.source.pin_layers);
  ASSERT_TRUE(less_pull);
  if (!less_pull)
    return;
  EXPECT_GT(less_pull->loadPf(), input.source.cap_limit_pf);
  const auto result = MaterializeTree(input, plan->nodes, plan->tree.roots);
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, result, plan->tree.metrics));
}

TEST(UnifiedCluster, BoundaryAlignmentRequiresDirectedTimingAndStopsAtTheEarliestReference)
{
  ClusterFixture fixture({100, 1000}, 4U, 6000, 10);
  auto& input = fixture.input;
  input.target_skew_ns = 0.08;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad({1150, 1000},
                  {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 1.02, .arrival_max_ns = 1.2, .sink_weight = 8U, .downstream_depth = 16U});
  for (const int x : {1300, 1340, 1380}) {
    fixture.addLoad({x, 1000});
  }
  bool linked = false;
  input.timed_early_loads = [&](std::span<const ClockLoad> loads, std::size_t reference) {
    EXPECT_EQ(reference, 0U);
    std::vector<bool> mask(loads.size(), linked);
    mask[reference] = false;
    return mask;
  };
  ClusterSynthMetrics isolated;
  ASSERT_TRUE(ClusterSynthesizer::build(input, &isolated).summary.success);
  EXPECT_EQ(isolated.boundary_delay_stages, 0U);
  linked = true;
  ClusterSynthMetrics timed;
  const auto result = ClusterSynthesizer::build(input, &timed);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  EXPECT_GT(timed.boundary_delay_stages, 0U);
  EXPECT_LT(timed.skewNs(), isolated.skewNs());
  EXPECT_LE(timed.max_path_depth, isolated.max_path_depth);
  // The latest endpoint remains in the retained region. An early leg
  // crossing the lower edge would shrink this window below its own spread.
  EXPECT_GE(timed.skewNs() + kTolerance, input.loads.front().arrival_max_ns - input.loads.front().arrival_min_ns);
  expectLegalMaterializedTree(input, result, timed);
}

TEST(UnifiedCluster, RadialAreaBudgetExcludesFixedDownstreamDelay)
{
  // A single source entry with the source at the receiver-box center
  // makes every partition order compare the same one-stage candidate.
  ClusterFixture fixture({160, 40}, 4U);
  auto& input = fixture.input;
  input.root_ignore_fanout = input.max_fanout - 1U;
  input.source.cap_limit_pf = 0.06;
  input.route_rc.resistance_per_um_ohm = 0.1;
  input.route_rc.capacitance_per_um_pf = 0.006;
  input.route_rc.timing_capacitance_per_um_pf = 0.006;
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  constexpr double fixed_ns = 2.0;
  for (auto point : {Point<int>{110, 40}, {166, 40}, {210, 40}}) {
    fixture.addLoad(point, {.kind = LoadKind::kExistingClockBranch,
                            .arrival_min_ns = fixed_ns,
                            .arrival_max_ns = fixed_ns,
                            .downstream_depth = 1U,
                            .downstream_generated_depth = 0U});
    frontier.push_back(nodes.size());
    nodes.emplace_back().load = input.loads.back();
  }
  const auto plan = [&](const ClusterSynthMetrics* incumbent) {
    return icts::clustering::PlanRadialTree(input, *timing, routing, placement, nodes, frontier, 1U, incumbent);
  };
  const auto shallow = plan(nullptr);
  ASSERT_TRUE(shallow);
  const auto& candidate = shallow->tree.metrics;
  ASSERT_EQ(candidate.max_generated_depth, 1U);
  ASSERT_GT(candidate.terminal_count, 0U);
  const double mean = candidate.weighted_arrival_sum_ns / candidate.terminal_count;
  ASSERT_GT(mean, fixed_ns);

  // The incumbent adds one stage but uses less area. The common latency
  // reverses the area-delay comparison even though the local tree wins.
  auto incumbent = candidate;
  ++incumbent.max_path_depth;
  ++incumbent.max_generated_depth;
  incumbent.buffer_area_um2 *= 0.75;
  incumbent.weighted_arrival_sum_ns += timing->stageDelay() * candidate.terminal_count;
  incumbent.arrival_max_ns += timing->stageDelay();
  const double baseline_mean = incumbent.weighted_arrival_sum_ns / incumbent.terminal_count;
  ASSERT_GT(candidate.buffer_area_um2 * mean, incumbent.buffer_area_um2 * baseline_mean);
  ASSERT_LT(candidate.buffer_area_um2 * (mean - fixed_ns), incumbent.buffer_area_um2 * (baseline_mean - fixed_ns));
  ASSERT_LT(candidate.buffer_area_um2 * candidate.max_generated_depth, incumbent.buffer_area_um2 * incumbent.max_generated_depth);
  EXPECT_TRUE(plan(&incumbent));

  auto equal_depth = incumbent;
  equal_depth.max_generated_depth = candidate.max_generated_depth;
  EXPECT_FALSE(plan(&equal_depth));
  auto earlier = incumbent;
  earlier.arrival_max_ns = candidate.arrival_max_ns - timing->stageDelay();
  EXPECT_FALSE(plan(&earlier));
  auto tied_mean = incumbent;
  tied_mean.weighted_arrival_sum_ns = candidate.weighted_arrival_sum_ns;
  EXPECT_FALSE(plan(&tied_mean));
  incumbent.buffer_area_um2 = candidate.buffer_area_um2 / incumbent.max_generated_depth;
  EXPECT_TRUE(plan(&incumbent));
  incumbent.buffer_area_um2 = std::nextafter(incumbent.buffer_area_um2, 0.0);
  EXPECT_FALSE(plan(&incumbent));
}

TEST(UnifiedCluster, RadialPlanConnectsNearLeavesOneStageEarlier)
{
  ClusterFixture fixture({0, 40}, 6U, 1000);
  auto& input = fixture.input;
  input.root_ignore_fanout = input.max_fanout - 1U;
  input.source.cap_limit_pf = 0.12;
  input.route_rc.resistance_per_um_ohm = 0.1;
  input.route_rc.capacitance_per_um_pf = 0.006;
  input.route_rc.timing_capacitance_per_um_pf = 0.006;
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  for (const int x : {210, 220, 602, 610, 618, 626, 630}) {
    fixture.addLoad({x, 40});
  }

  std::vector<ClusterNode> nodes;
  for (const auto& terminal : input.loads) {
    nodes.emplace_back().load = terminal;
  }
  LoadGroup frontier;
  for (std::size_t id = 0; id < input.loads.size(); ++id) {
    const auto& load = input.loads[id];
    auto driver = placement.selectRadialAt(std::span(&load, 1U), Polarity::kNonInverted, load.access_geom.point, 0.0, 0.0);
    ASSERT_TRUE(driver);
    frontier.push_back(nodes.size());
    nodes.push_back({driver->load, {id}, std::move(driver), 1U});
  }

  const auto plan = icts::clustering::PlanRadialTree(input, *timing, routing, placement, nodes, frontier, 3U);
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->tree.roots.size(), 1U);
  EXPECT_EQ(plan->tree.metrics.depths, (LoadGroup{2U, 2U, 3U, 3U, 3U, 3U, 3U}));
  const auto result = MaterializeTree(input, plan->nodes, plan->tree.roots);
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, result, plan->tree.metrics));
}

TEST(UnifiedCluster, RejectsSourceRouteAboveMeasuredOccupancyCap)
{
  ClusterFixture fixture({0, 40}, 4U);
  auto& input = fixture.input;
  input.source.default_port_cap_budget = true;
  fixture.addLoad({200, 40});
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = input.route_rc.dbu_per_um;
  technology.layers.resize(1U);
  auto& layer = technology.layers.front();
  layer.horizontal = true;
  layer.preferred_pitch_dbu = 10;
  layer.area_capacitance_pf_per_um2 = 0.001;
  layer.edge_capacitance_pf_per_um = 0.001;
  input.route_rc.metal_width_um = 1.0;
  input.route_rc.coupling_layer = icts::DescribeClockWireCoupling(technology, 0);
  const std::array wires{icts::ClockWireRect{380, 380, 390, 390}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 400, 400}, wires, technology);
  ASSERT_TRUE(occupancy.has_value());
  input.occupancy = std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy);
  const RouteEstimator routing(input.route_rc, {}, {}, input.occupancy);
  const auto route = routing.measure(input.source.point, input.loads);
  ASSERT_TRUE(route.has_value());
  if (!route)
    return;
  ASSERT_DOUBLE_EQ(route->loadPf(), std::max(route->physical_load_pf, route->timing_load_pf));
  input.source.cap_limit_pf = route->loadPf() - kTolerance;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{input.loads.front(), {}}};
  AssignmentWork work;
  icts::clustering::DirectClosureRejections rejections;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, {0U}, work, nullptr, &rejections);
  EXPECT_GT(rejections.cap, 0U);
  if (closed) {
    EXPECT_NE(closed->candidate_kind, "direct");
  }
}

TEST(UnifiedCluster, SingleSinkLeafUsesOpenUpperBypassInsteadOfBasePairDetour)
{
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .resistance_per_um_ohm = 1.0, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  const ClockRouteObstructions upper_open{};
  ClockRouteObstructions base_blocked;
  base_blocked.vertical_blocked = {{100, 100, 500, 200}};
  base_blocked.horizontal_blocked = {{100, 100, 500, 200}};
  const RouteEstimator routing(rc, upper_open, base_blocked);
  const RouteEstimator base_only(rc, base_blocked);

  for (const auto kind : {LoadKind::kSinkMacro, LoadKind::kSinkFF}) {
    const ClockLoad sink{.kind = kind, .access_geom = {.point = {300, 250}}, .pin_cap_pf = 0.005, .slew_limit_ns = 0.5};
    const auto measured = routing.measure({300, 50}, std::span(&sink, 1U));
    const auto base = base_only.measure({300, 50}, std::span(&sink, 1U));
    ASSERT_TRUE(measured.has_value());
    ASSERT_TRUE(base.has_value());
    EXPECT_NEAR(measured->wirelength_um, 20.0, kTolerance);
    EXPECT_GT(base->wirelength_um, 50.0);
  }

  // A shared multi-load leaf straddling the base-pair macro wall still prices the base-pair detour.
  const std::array shared{
      ClockLoad{.kind = LoadKind::kSinkFF, .access_geom = {.point = {300, 50}}, .pin_cap_pf = 0.005, .slew_limit_ns = 0.5},
      ClockLoad{.kind = LoadKind::kSinkMacro, .access_geom = {.point = {300, 250}}, .pin_cap_pf = 0.005, .slew_limit_ns = 0.5},
  };
  const auto shared_route = routing.measure({300, 50}, shared);
  const auto shared_base = base_only.measure({300, 50}, shared);
  ASSERT_TRUE(shared_route.has_value());
  ASSERT_TRUE(shared_base.has_value());
  EXPECT_DOUBLE_EQ(shared_route->wirelength_um, shared_base->wirelength_um);
}

TEST(UnifiedCluster, TrappedMacroLeafEscapesBehindPlacementHaloPinchedRowAndMatchesRouter)
{
  // Three Row-1 macros separated by 30-DBU inter-macro vertical channels under a shared placement halo.
  ClusterFixture fixture({100, 100}, 4U, 2000, 10);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 1.0, .capacitance_per_um_pf = 0.0025, .timing_capacitance_per_um_pf = 0.0025};
  input.max_cap_pf = 0.15;
  input.source.cap_limit_pf = 0.15;

  constexpr icts::ClockWireRect row1_left{100, 1000, 550, 1040};
  constexpr icts::ClockWireRect row1_mid{580, 1000, 1030, 1040};
  constexpr icts::ClockWireRect row1_right{1060, 1000, 1510, 1040};
  constexpr icts::ClockWireRect row1_pinched{100, 1000, 1510, 1040};
  constexpr icts::ClockWireRect row2_mid{580, 1070, 1030, 1110};
  input.obstructions = {
      .vertical_blocked = {row1_pinched, row2_mid},
      .horizontal_blocked = {},
      .via_blocked = {row1_left, row1_mid, row1_right, row2_mid},
      .physical_vertical_blocked = {row1_left, row1_mid, row1_right, row2_mid},
      .physical_horizontal_blocked = {},
      .has_placement_halo_pinch = true,
  };
  input.pin_access_obstructions.vertical_blocked = {row1_left, row1_mid, row1_right, row2_mid};
  input.pin_access_obstructions.horizontal_blocked = {row1_left, row1_mid, row1_right, row2_mid};
  // Placement halo blocks stdcells across the whole macro array and its 30-DBU south margin.
  input.placement.blockages.push_back({.bounds = {70, 970, 1540, 2000}, .max_density = std::nullopt});

  const ClockLoad macro_load{
      .kind = LoadKind::kSinkMacro,
      .access_geom = {.point = {805, 1070}},
      .pin_cap_pf = 0.004,
      .slew_limit_ns = 0.5,
      .polarity = Polarity::kNonInverted,
      .sink_weight = 1U,
  };
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const RouteEstimator routing(input.route_rc, input.obstructions, input.pin_access_obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);

  // Midpoint south of Row 1 requires a U-turn around row1_mid (~55 um -> 0.14+ pF);
  // escape at the channel entrance (x=580 or x=1030) cuts it to ~33 um (~0.086 pF).
  const auto midpoint_route = routing.measure({805, 960}, std::span(&macro_load, 1U));
  ASSERT_TRUE(midpoint_route.has_value());
  EXPECT_GT(midpoint_route->wirelength_um, 50.0);

  const auto selected = placement.select(std::span(&macro_load, 1U), Polarity::kNonInverted);
  ASSERT_TRUE(selected.has_value());
  EXPECT_EQ(selected->anchor, AnchorKind::kMacroEscape);
  EXPECT_LT(selected->route.wirelength_um, 40.0);
  EXPECT_LE(std::max(selected->route.physical_load_pf, selected->route.timing_load_pf), input.max_cap_pf);

  // Router::buildRoutedClockNetTree agrees with RouteEstimator for dedicated macro leaves
  // and keeps trunks detouring around the placement-halo pinched slab.
  struct ResetObstructions
  {
    ~ResetObstructions() { icts::Router::clearClockRouteObstructions(); }
  };
  const ResetObstructions reset;
  icts::Router::installClockRouteObstructions(input.obstructions);

  icts::Inst buf_inst("leaf_buf", "BUF", icts::InstType::kBuffer, selected->output);
  icts::Inst macro_inst("sram_cut", "SRAM", icts::InstType::kMacroBlock, {580, 1070});
  icts::Inst trunk_inst("trunk_buf", "BUF", icts::InstType::kBuffer, {805, 1070});
  Pin drv_pin("Y", icts::PinType::kOut, selected->output);
  Pin macro_pin("CLK", icts::PinType::kIn, macro_load.access_geom.point);
  Pin trunk_pin("A", icts::PinType::kIn, {805, 1070});
  drv_pin.set_inst(&buf_inst);
  macro_pin.set_inst(&macro_inst);
  trunk_pin.set_inst(&trunk_inst);

  icts::Net macro_net("macro_leaf_net");
  macro_net.set_driver(&drv_pin);
  macro_net.set_loads({&macro_pin});
  const auto macro_tree = icts::Router::buildRoutedClockNetTree(macro_net);
  ASSERT_TRUE(macro_tree.validate());
  double macro_tree_um = 0.0;
  for (const auto& edge : macro_tree.get_edges()) {
    macro_tree_um += static_cast<double>(edge.routed_distance) / input.route_rc.dbu_per_um;
  }
  EXPECT_NEAR(macro_tree_um, selected->route.wirelength_um, kTolerance);

  icts::Net trunk_net("trunk_net");
  trunk_net.set_driver(&drv_pin);
  trunk_net.set_loads({&trunk_pin});
  const auto trunk_tree = icts::Router::buildRoutedClockNetTree(trunk_net);
  ASSERT_TRUE(trunk_tree.validate());
  double trunk_tree_um = 0.0;
  for (const auto& edge : trunk_tree.get_edges()) {
    trunk_tree_um += static_cast<double>(edge.routed_distance) / input.route_rc.dbu_per_um;
  }
  EXPECT_GT(trunk_tree_um, 100.0);

  // When the closer edge (x=580) is placement-blocked, escape corners still find the open opposite edge (x=1030).
  input.placement.blockages.push_back({.bounds = {0, 0, 800, 2000}, .max_density = std::nullopt});
  const DriverPlacement east_only(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto east_selected = east_only.select(std::span(&macro_load, 1U), Polarity::kNonInverted);
  ASSERT_TRUE(east_selected.has_value());
  EXPECT_GE(east_selected->output.get_x(), 1020);
  EXPECT_LT(east_selected->route.wirelength_um, 40.0);
}

TEST(UnifiedCluster, SingleInvertedRawLoadFallsBackToNonInvertingLeafDriverWhenInverterCannotReach)
{
  ClusterFixture fixture({100, 100}, 4U, 1000, 10);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 1.0, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  input.max_cap_pf = 0.20;
  input.source.cap_limit_pf = 0.20;

  // Give the buffer higher output cap limit (0.20 pF) than the weak inverter (0.04 pF).
  auto inv = input.masters.front();
  inv.liberty.cell_master = "WEAK_INV";
  inv.liberty.area_um2 = 1.0;
  inv.liberty.timing_arc.positive_unate = false;
  inv.liberty.timing_arc.negative_unate = true;
  inv.liberty.output_cap_limit_pf = 0.04;
  inv.output_limits.cap_pf = 0.04;
  input.masters.push_back(std::move(inv));

  // Block placement around the inverted sink so the nearest legal driver is 40 um away (~0.085 pF > 0.04 pF, <= 0.20 pF).
  input.placement.blockages.push_back({.bounds = {100, 120, 900, 920}, .max_density = std::nullopt});
  fixture.addLoad({500, 520}, {.kind = LoadKind::kSinkMacro, .polarity = Polarity::kInverted});

  const auto tree = ClusterSynthesizer::build(input);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_GE(tree.output.inserted_insts.size(), 2U);
  EXPECT_TRUE(std::ranges::any_of(tree.output.inserted_insts, [](const auto& inst) -> bool { return inst->get_cell_master() == "TESTBUF"; }));
  EXPECT_TRUE(std::ranges::any_of(tree.output.inserted_insts, [](const auto& inst) -> bool { return inst->get_cell_master() == "WEAK_INV"; }));
}

TEST(UnifiedCluster, WeakSourceSnapRejectionShortensFirstHopWithoutRepeaterChainExplosion)
{
  constexpr double slew_limit = 0.10;
  for (const bool require_zero_reach : {false, true}) {
    SCOPED_TRACE(require_zero_reach ? "shrinks to zero reach" : "shrinks to intermediate reach");
    const Point<int> source{10000, 18000};
    const Point<int> sink{48000, 18000};
    ClusterFixture fixture(source, 4U, 80000, 1800);
    auto& input = fixture.input;
    input.minimum_route_pitch_dbu = 200.0;
    input.placement.rows.front().site_width_dbu = 200;
    input.placement.rows.front().pitch_x_dbu = 200;
    input.placement.rows.front().site_height_dbu = 1800;
    input.placement.rows.front().pitch_y_dbu = 1800;
    input.placement.rows.front().count_x = 400;
    input.placement.rows.front().count_y = 40;
    input.route_rc = {.dbu_per_um = 1000, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00025, .timing_capacitance_per_um_pf = 0.00025};

    // Place buffer input +2 um east of its output so targeting output at hop.reach_dbu
    // pushes the legalized input pin past the weak source's slew-limited reach.
    auto& buf = input.masters.front();
    buf.liberty.input_cap_pf = 0.0035;
    buf.liberty.output_cap_limit_pf = 0.15;
    buf.geometry.width_dbu = 8000;
    buf.geometry.height_dbu = 1800;
    buf.geometry.input_offset_dbu = {2400, 0};
    buf.geometry.output_offset_dbu = {400, 0};

    input.source.cap_limit_pf = 0.05;
    input.source.slew_ns = {0.05, 0.05};
    input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
    auto& gate = *input.source.liberty;
    gate.cell_master = "WEAK_ICG";
    gate.output_slew_limit_ns = slew_limit;
    gate.clock_gate
        = icts::FastStaClockGateModel{.clock_port = gate.input_port, .output_port = gate.output_port, .enable_ports = {"EN"}, .output_expression = "A & EN"};
    // Require wire <= ~2.05 um (require_zero_reach=true: pin offset 2.0 um forces reach
    // all the way to 0.0) or wire <= ~3.14 um (intermediate reach works after shortening,
    // whereas unfixed count-doubling explodes to 64 repeaters on the 38 um leg).
    const double cap_slope = require_zero_reach ? 14.95 : 14.0;
    for (auto& table : gate.timing_arc.slew_tables) {
      table.values.clear();
      for (const double slew : table.axes[0].values) {
        for (const double cap : table.axes[1].values) {
          table.values.push_back(0.015 + 0.5 * slew + cap_slope * cap);
        }
      }
    }
    fixture.addLoad(sink, {.kind = LoadKind::kExistingClockBranch});

    const RouteEstimator routing(input.route_rc, input.obstructions);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    ASSERT_TRUE(timing);
    const DriverPlacement placement(*timing, routing, input.placement, source, input.max_slew_ns);
    std::vector<ClusterNode> nodes{{.load = input.loads.front(), .children = {}}};
    AssignmentWork work;
    const auto closed = CloseTree(input, routing, placement, *timing, nodes, {0U}, work);
    ASSERT_TRUE(closed);
    ASSERT_EQ(closed->roots.size(), 1U);
    // Single-stage closure: shortening reach avoids power-of-2 repeater chain explosion
    // and keeps minimum == 1 even when reach shrinks to 0.0.
    EXPECT_EQ(nodes.size(), 2U);

    ClusterSynthMetrics metrics;
    const auto result = ClusterSynthesizer::build(input, &metrics);
    ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
    EXPECT_EQ(result.output.inserted_insts.size(), 1U);
    EXPECT_EQ(metrics.depths, (std::vector<std::size_t>{1U}));
    expectLegalMaterializedTree(input, result, metrics);
  }
}

TEST(UnifiedCluster, WeakSourceWithWeakFirstHopMasterStillSubdividesDownstreamLeg)
{
  constexpr double slew_limit = 0.10;
  const Point<int> source{10000, 18000};
  const Point<int> sink{110000, 18000};
  ClusterFixture fixture(source, 4U, 140000, 1800);
  auto& input = fixture.input;
  input.minimum_route_pitch_dbu = 200.0;
  input.placement.rows.front().site_width_dbu = 200;
  input.placement.rows.front().pitch_x_dbu = 200;
  input.placement.rows.front().site_height_dbu = 1800;
  input.placement.rows.front().pitch_y_dbu = 1800;
  input.placement.rows.front().count_x = 700;
  input.placement.rows.front().count_y = 60;
  input.route_rc = {.dbu_per_um = 1000, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00025, .timing_capacitance_per_um_pf = 0.00025};

  // SMALL_BUF is the only master light enough for the weak source, but its own
  // output cap can only reach ~20 um, so the 100 um leg still requires downstream repeaters.
  auto& small = input.masters.front();
  small.liberty.cell_master = "SMALL_BUF";
  small.liberty.input_cap_pf = 0.003;
  small.liberty.output_cap_limit_pf = 0.025;
  small.geometry.width_dbu = 2000;
  small.geometry.height_dbu = 1800;
  small.geometry.input_offset_dbu = {1600, 0};
  small.geometry.output_offset_dbu = {200, 0};

  auto large = small;
  large.liberty.cell_master = "LARGE_BUF";
  large.liberty.input_cap_pf = 0.015;
  large.liberty.output_cap_limit_pf = 0.15;
  large.liberty.area_um2 = 2.0 * small.liberty.area_um2;
  large.geometry.width_dbu = 4000;
  input.masters.push_back(large);

  input.source.cap_limit_pf = 0.05;
  input.source.slew_ns = {0.05, 0.05};
  input.source.liberty = makeMaster(false, input.source.cap_limit_pf).liberty;
  auto& gate = *input.source.liberty;
  gate.cell_master = "WEAK_ICG";
  gate.output_slew_limit_ns = slew_limit;
  gate.clock_gate
      = icts::FastStaClockGateModel{.clock_port = gate.input_port, .output_port = gate.output_port, .enable_ports = {"EN"}, .output_expression = "A & EN"};
  for (auto& table : gate.timing_arc.slew_tables) {
    table.values.clear();
    for (const double slew : table.axes[0].values) {
      for (const double cap : table.axes[1].values) {
        table.values.push_back(0.015 + 0.5 * slew + 15.0 * cap);
      }
    }
  }
  fixture.addLoad(sink, {.kind = LoadKind::kExistingClockBranch});

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_EQ(result.output.tree_output.root_input_pins.size(), 1U);
  EXPECT_EQ(result.output.tree_output.root_input_pins.front()->get_inst()->get_cell_master(), "SMALL_BUF");
  EXPECT_GE(result.output.inserted_insts.size(), 2U);
  EXPECT_LE(result.output.inserted_insts.size(), 8U);
  expectLegalMaterializedTree(input, result, metrics);
}

TEST(UnifiedCluster, SourceEntranceGapEnforcesMeasuredRouteCap)
{
  auto tech = std::make_shared<icts::ClockWireTechnology>();
  tech->dbu_per_um = 10;
  tech->horizontal_layer = 0;
  tech->vertical_layer = 1;
  tech->layers.resize(2);
  for (std::size_t i = 0U; i < tech->layers.size(); ++i) {
    auto& layer = tech->layers[i];
    layer.horizontal = i == 0U;
    layer.preferred_pitch_dbu = 2;
    layer.width_dbu = 1;
    layer.sheet_resistance_ohm = 1.0;
    layer.area_capacitance_pf_per_um2 = 0.001;
    layer.edge_capacitance_pf_per_um = 0.00045;
  }
  // Base ground cap on horizontal layer is 0.1 * 0.001 + 2 * 0.00045 = 0.001 pF/um;
  // routed occupancy doubles it to 0.002 pF/um. A sparse occupancy tile keeps
  // real physical/timing load near 0.001 pF/um while loadPf() is ~0.002 pF/um.
  const std::array signals{icts::ClockWireRect{0, 0, 1, 1}};
  const auto map = icts::ClockWireOccupancyMap::build({0, 0, 2000, 200}, signals, *tech);
  ASSERT_TRUE(map.has_value());

  ClusterFixture fixture({10, 40}, 4U, 1200, 10);
  auto& input = fixture.input;
  input.technology = tech;
  input.occupancy = std::make_shared<const icts::ClockWireOccupancyMap>(*map);
  input.route_rc = {
      .dbu_per_um = 10,
      .resistance_per_um_ohm = 1.0,
      .capacitance_per_um_pf = 0.001,
      .timing_capacitance_per_um_pf = 0.001,
      .coupling_layer = icts::DescribeClockWireCoupling(*tech, 0),
      .metal_width_um = 0.1,
  };
  input.max_cap_pf = 0.08;
  input.source.cap_limit_pf = 0.08;
  input.source.liberty = makeMaster(false, 0.5).liberty;
  input.source.slew_ns = {0.05, 0.05};
  fixture.addLoad({900, 40}, {.kind = LoadKind::kExistingClockBranch});

  // Block placement across the full core height within 50 um of the source:
  input.placement.blockages.push_back({.bounds = {0, 0, 510, 2000}, .max_density = std::nullopt});
  ClusterSynthMetrics metrics;
  const auto feasible = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(feasible.summary.success) << feasible.summary.failure_reason;
  EXPECT_LE(metrics.source_load_pf, input.source.cap_limit_pf);
  ASSERT_EQ(feasible.output.tree_output.root_input_pins.size(), 1U);
  EXPECT_LE(feasible.output.tree_output.root_input_pins.front()->get_location().get_x(), 540);

  // Pushing the blockage to 90 um makes real physical/timing cap > 0.08 pF;
  // real electrical capacitance must still be enforced strictly.
  input.placement.blockages.back().bounds = {0, 0, 910, 2000};
  const auto infeasible = ClusterSynthesizer::build(input);
  EXPECT_FALSE(infeasible.summary.success);
}

TEST(UnifiedCluster, MeasuresLibraryUnitBufferDelayAtNominalSlew)
{
  ClusterFixture fixture({0, 40}, 8U);
  auto& cell = fixture.input.masters.front().liberty;
  for (auto& table : cell.timing_arc.delay_tables) {
    table.values.clear();
    for (const double slew : table.axes[0].values)
      for (const double cap : table.axes[1].values)
        table.values.push_back(0.05 + 0.30 * slew + 0.50 * cap);
  }
  const auto stage = icts::MeasureLibraryStageTiming(fixture.input.masters, fixture.input.max_cap_pf, fixture.input.max_slew_ns, &fixture.input.route_rc);
  ASSERT_TRUE(stage.has_value());
  if (!stage)
    return;
  EXPECT_GT(stage->median_slew_ns, 0.0);
  EXPECT_GT(stage->unit_buffer_delay_ns, stage->fastest_delay_ns);
  const double expected = 0.05 + 0.30 * stage->median_slew_ns + 0.50 * std::min(cell.input_cap_pf, fixture.input.max_cap_pf);
  EXPECT_NEAR(stage->unit_buffer_delay_ns, expected, 1e-4);
}

TEST(UnifiedCluster, ContractTreeDepthPreservesIrreducibleWideTreeCleanly)
{
  ClusterFixture fixture({0, 400}, 4U, 2400, 10);
  auto& input = fixture.input;
  input.max_cap_pf = 0.12;
  input.source.cap_limit_pf = 0.12;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.3, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.001};
  for (int row = 0; row < 4; ++row)
    for (int col = 0; col < 8; ++col)
      fixture.addLoad({200 + col * 140, 100 + row * 120});
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  if (!timing)
    return;
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads)
    nodes.emplace_back().load = load;
  LoadGroup frontier(input.loads.size());
  std::iota(frontier.begin(), frontier.end(), 0U);
  AssignmentWork work;
  const auto append_level = [&](const LoadGroup& level_nodes, std::size_t group_size) -> LoadGroup {
    LoadGroup next;
    for (std::size_t i = 0U; i < level_nodes.size(); i += group_size) {
      const auto end = std::min(level_nodes.size(), i + group_size);
      LoadGroup group(level_nodes.begin() + static_cast<std::ptrdiff_t>(i), level_nodes.begin() + static_cast<std::ptrdiff_t>(end));
      std::vector<ClockLoad> loads;
      std::size_t height = 0U;
      for (const auto id : group) {
        loads.push_back(nodes[id].load);
        height = std::max(height, nodes[id].height);
      }
      auto driver = placement.selectMerge(loads, input.source.polarity);
      EXPECT_TRUE(driver.has_value());
      if (!driver)
        return {};
      next.push_back(nodes.size());
      nodes.push_back({driver->load, std::move(group), std::move(driver), height + 1U});
    }
    return next;
  };
  frontier = append_level(frontier, 4U);
  ASSERT_EQ(frontier.size(), 8U);
  frontier = append_level(frontier, 2U);
  ASSERT_EQ(frontier.size(), 4U);
  auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  ASSERT_TRUE(closed.has_value());
  if (!closed)
    return;
  const auto depth_before = std::ranges::max(closed->metrics.depths);
  const auto nodes_before = nodes.size();
  icts::clustering::ContractTreeDepth(input, routing, placement, *timing, nodes, *closed);
  EXPECT_LE(std::ranges::max(closed->metrics.depths), depth_before);
  EXPECT_EQ(closed->metrics.terminal_count, input.loads.size());
  if (std::ranges::max(closed->metrics.depths) == depth_before) {
    EXPECT_EQ(nodes.size(), nodes_before);
  }
  const auto result = MaterializeTree(input, nodes, closed->roots);
  ASSERT_NO_FATAL_FAILURE(expectLegalMaterializedTree(input, result, closed->metrics));
}

TEST(UnifiedCluster, ClusterHuddlerMoveCacheMatchesUncachedHuddle)
{
  ClusterFixture fixture({0, 400}, 4U, 2400, 10);
  auto& input = fixture.input;
  input.max_cap_pf = 0.25;
  input.source.cap_limit_pf = 0.25;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.2, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.001};
  for (int group = 0; group < 3; ++group) {
    const int base_x = 1200 + group * 200;
    const int base_y = 200 + group * 220;
    fixture.addLoad({base_x, base_y});
    fixture.addLoad({base_x + 40, base_y + 40});
  }
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  if (!timing)
    return;
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads) {
    nodes.emplace_back().load = load;
  }
  LoadGroup frontier;
  for (std::size_t i = 0U; i < input.loads.size(); i += 2U) {
    const LoadGroup group{i, i + 1U};
    const std::array loads{nodes[i].load, nodes[i + 1U].load};
    auto driver = placement.selectMerge(loads, input.source.polarity);
    ASSERT_TRUE(driver.has_value());
    frontier.push_back(nodes.size());
    nodes.push_back({driver->load, group, std::move(driver), 1U});
  }
  const icts::clustering::ClusterHuddler huddler(nodes, frontier, *timing, routing, 10.0);
  icts::clustering::ClusterHuddler::MoveCache move_cache;
  move_cache.target = input.source.point;
  move_cache.extend_leaves = false;
  move_cache.furthest[0].resize(frontier.size());
  move_cache.furthest[1].resize(frontier.size());

  const std::array subsets{LoadGroup{0U, 1U}, LoadGroup{1U, 2U}, LoadGroup{0U, 1U, 2U}, LoadGroup{0U, 2U}};
  for (const auto& subset : subsets) {
    const auto uncached = huddler.huddleCluster(subset, placement, input.source.polarity, false, input.source.point, nullptr);
    const auto cached = huddler.huddleCluster(subset, placement, input.source.polarity, false, input.source.point, &move_cache);
    ASSERT_EQ(cached.has_value(), uncached.has_value());
    if (cached && uncached) {
      ASSERT_EQ(cached->driver.has_value(), uncached->driver.has_value());
      if (cached->driver && uncached->driver) {
        EXPECT_EQ(cached->driver->output, uncached->driver->output);
        EXPECT_EQ(cached->driver->master, uncached->driver->master);
        EXPECT_DOUBLE_EQ(cached->driver->load.arrival_max_ns, uncached->driver->load.arrival_max_ns);
      }
      ASSERT_EQ(cached->pulled_children.size(), uncached->pulled_children.size());
      for (std::size_t idx = 0U; idx < cached->pulled_children.size(); ++idx) {
        EXPECT_EQ(cached->pulled_children[idx].member, uncached->pulled_children[idx].member);
        EXPECT_EQ(cached->pulled_children[idx].driver.output, uncached->pulled_children[idx].driver.output);
        EXPECT_EQ(cached->pulled_children[idx].driver.master, uncached->pulled_children[idx].driver.master);
      }
    }
  }
  EXPECT_TRUE(std::ranges::any_of(move_cache.furthest[0], [](const auto& entry) { return entry.has_value(); })
              || std::ranges::any_of(move_cache.furthest[1], [](const auto& entry) { return entry.has_value(); }));
}

TEST(UnifiedCluster, ClusterHuddlerSurvivesNodeVectorReallocation)
{
  ClusterFixture fixture({0, 400}, 4U, 2400, 10);
  auto& input = fixture.input;
  input.max_cap_pf = 0.25;
  input.source.cap_limit_pf = 0.25;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.2, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.001};
  for (int group = 0; group < 3; ++group) {
    const int base_x = 1200 + group * 200;
    const int base_y = 200 + group * 220;
    fixture.addLoad({base_x, base_y});
    fixture.addLoad({base_x + 40, base_y + 40});
  }
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  if (!timing) {
    return;
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  for (const auto& load : input.loads) {
    auto& node = nodes.emplace_back();
    node.load = load;
    node.load.access_geom.pin_layers = {1, 2};
  }
  LoadGroup frontier;
  for (std::size_t i = 0U; i < input.loads.size(); i += 2U) {
    const LoadGroup group{i, i + 1U};
    const std::array loads{nodes[i].load, nodes[i + 1U].load};
    auto driver = placement.selectMerge(loads, input.source.polarity);
    ASSERT_TRUE(driver.has_value());
    driver->load.access_geom.pin_layers = {3, 4};
    frontier.push_back(nodes.size());
    nodes.push_back({driver->load, group, std::move(driver), 1U});
  }
  const icts::clustering::ClusterHuddler huddler(nodes, frontier, *timing, routing, 10.0);
  const LoadGroup subset{0U, 1U, 2U};
  const auto before = huddler.huddleCluster(subset, placement, input.source.polarity, false, input.source.point);
  ASSERT_TRUE(before.has_value());

  // Force multiple reallocations of both backing vectors and clear frontier.
  const auto* old_nodes_data = nodes.data();
  for (std::size_t extra = 0U; extra < 256U || nodes.data() == old_nodes_data; ++extra) {
    nodes.push_back(nodes.back());
  }
  ASSERT_NE(nodes.data(), old_nodes_data);
  frontier.clear();
  frontier.shrink_to_fit();

  const auto after = huddler.huddleCluster(subset, placement, input.source.polarity, false, input.source.point);
  ASSERT_TRUE(after.has_value());
  ASSERT_EQ(after->driver.has_value(), before->driver.has_value());
  if (after->driver && before->driver) {
    EXPECT_EQ(after->driver->output, before->driver->output);
    EXPECT_EQ(after->driver->master, before->driver->master);
    EXPECT_DOUBLE_EQ(after->driver->load.arrival_max_ns, before->driver->load.arrival_max_ns);
  }
  ASSERT_EQ(after->pulled_children.size(), before->pulled_children.size());
  for (std::size_t idx = 0U; idx < after->pulled_children.size(); ++idx) {
    EXPECT_EQ(after->pulled_children[idx].member, before->pulled_children[idx].member);
    EXPECT_EQ(after->pulled_children[idx].driver.output, before->pulled_children[idx].driver.output);
  }
}

TEST(UnifiedCluster, CloseTreeAndBuildClusterLevelMatchWithCertificationReuse)
{
  ClusterFixture fixture({0, 600}, 16U, 3200, 10);
  auto& input = fixture.input;
  input.max_cap_pf = 0.25;
  input.source.cap_limit_pf = 0.25;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.2, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.001};
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      const int x = 400 + col * 360;
      const int y = 200 + row * 280;
      fixture.addLoad({x, y});
      fixture.addLoad({x + 30, y + 30});
    }
  }
  const RouteEstimator routing(input.route_rc, {});
  const auto timing = StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  if (!timing) {
    return;
  }
  const DriverPlacement base_placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const DriverPlacement cached_placement = base_placement.withCertificationReuse();
  std::vector<ClusterNode> base_nodes;
  for (const auto& load : input.loads) {
    base_nodes.emplace_back().load = load;
  }
  LoadGroup frontier;
  for (std::size_t i = 0U; i < input.loads.size(); i += 2U) {
    const LoadGroup group{i, i + 1U};
    const std::array loads{base_nodes[i].load, base_nodes[i + 1U].load};
    auto driver = base_placement.selectMerge(loads, input.source.polarity);
    ASSERT_TRUE(driver.has_value());
    frontier.push_back(base_nodes.size());
    base_nodes.push_back({driver->load, group, std::move(driver), 1U});
  }
  auto cached_nodes = base_nodes;
  AssignmentWork base_work;
  AssignmentWork cached_work;
  const auto base_closed = CloseTree(input, routing, base_placement, *timing, base_nodes, frontier, base_work);
  const auto cached_closed = CloseTree(input, routing, cached_placement, *timing, cached_nodes, frontier, cached_work);
  ASSERT_TRUE(base_closed.has_value());
  ASSERT_TRUE(cached_closed.has_value());
  EXPECT_EQ(cached_closed->roots.size(), base_closed->roots.size());
  EXPECT_DOUBLE_EQ(cached_closed->metrics.buffer_area_um2, base_closed->metrics.buffer_area_um2);
  EXPECT_DOUBLE_EQ(cached_closed->metrics.arrival_max_ns, base_closed->metrics.arrival_max_ns);
  EXPECT_DOUBLE_EQ(cached_closed->metrics.routed_wirelength_um, base_closed->metrics.routed_wirelength_um);
}

TEST(UnifiedCluster, NonConvexMacroBanksPreserveOpenCoreChannelsInEscapeObstacles)
{
  const auto master = makeMaster(false, 0.2, 1.0);
  const std::vector<DriverMaster> masters{master};
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .resistance_per_um_ohm = 0.2, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.001};
  const auto timing = StageTimingModel::calibrate(masters, rc, 0.2, 0.5);
  ASSERT_TRUE(timing.has_value());

  const auto make_env = [&](const std::vector<icts::Rect<int>>& macros) {
    icts::CellPlacementEnvironment env;
    env.core = {0, 0, 1000, 1000};
    env.rows.push_back({.name = "R0",
                        .site_name = "core",
                        .origin = {0, 0},
                        .count_x = 250,
                        .count_y = 250,
                        .pitch_x_dbu = 4,
                        .pitch_y_dbu = 4,
                        .site_width_dbu = 4,
                        .site_height_dbu = 4,
                        .orientation = icts::CellOrientation::kN});
    for (const auto& box : macros) {
      env.footprints.push_back({box, true});
    }
    return env;
  };
  const auto any_overlaps = [](const std::vector<icts::Rect<int>>& boxes, const icts::Rect<int>& probe) {
    return std::ranges::any_of(boxes, [&](const auto& box) {
      return box.get_min_x() < probe.get_max_x() && probe.get_min_x() < box.get_max_x() && box.get_min_y() < probe.get_max_y()
             && probe.get_min_y() < box.get_max_y();
    });
  };
  const auto covers_point
      = [](const std::vector<icts::Rect<int>>& boxes, const Point<int>& pt) { return std::ranges::any_of(boxes, [&](const auto& box) { return box.contains(pt); }); };

  // 1. L-shaped macro bank with narrow unplaceable 2-dbu gaps (<= min_cell_span = 4).
  {
    const auto env = make_env({{0, 0, 200, 400}, {0, 402, 200, 800}, {202, 0, 600, 200}, {602, 0, 1000, 200}});
    const auto obstacles = icts::clustering::CollectMacroEscapeObstacles(env, *timing);
    EXPECT_FALSE(any_overlaps(obstacles, {201, 201, 1000, 800}));
    EXPECT_TRUE(covers_point(obstacles, {100, 401}));  // Vertical gap sealed.
    EXPECT_TRUE(covers_point(obstacles, {201, 100}));  // Horizontal gap sealed.
    EXPECT_TRUE(covers_point(obstacles, {601, 100}));  // Horizontal gap sealed.
  }

  // 2. U-shaped memory bay around an open interior stdcell core [200, 800] x [200, 900].
  {
    const auto env = make_env({{0, 0, 200, 900}, {202, 0, 798, 200}, {800, 0, 1000, 900}});
    const auto obstacles = icts::clustering::CollectMacroEscapeObstacles(env, *timing);
    EXPECT_FALSE(any_overlaps(obstacles, {201, 201, 799, 900}));
    EXPECT_TRUE(covers_point(obstacles, {201, 100}));
    EXPECT_TRUE(covers_point(obstacles, {799, 100}));
  }

  // 3. Perimeter ring of macro banks around a central stdcell core [200, 800] x [200, 800].
  {
    const auto env = make_env({{0, 0, 1000, 200}, {0, 800, 1000, 1000}, {0, 202, 200, 798}, {800, 202, 1000, 798}});
    const auto obstacles = icts::clustering::CollectMacroEscapeObstacles(env, *timing);
    EXPECT_FALSE(any_overlaps(obstacles, {201, 201, 799, 799}));
    EXPECT_TRUE(covers_point(obstacles, {100, 201}));
    EXPECT_TRUE(covers_point(obstacles, {900, 799}));
  }

  // 4. Stacked 2x2 rectangular macro array with narrow gaps still collapses cleanly into 1 rectangle.
  {
    const auto env = make_env({{100, 100, 300, 300}, {302, 100, 502, 300}, {100, 302, 300, 502}, {302, 302, 502, 502}});
    const auto obstacles = icts::clustering::CollectMacroEscapeObstacles(env, *timing);
    ASSERT_EQ(obstacles.size(), 1U);
    EXPECT_EQ(obstacles.front(), (icts::Rect<int>{100, 100, 502, 502}));
  }
}

TEST(UnifiedCluster, RootClosureUsesOpenCoreChannelInsideRingAndUBankMacros)
{
  // Perimeter ring of macro banks (narrow 2-dbu gaps <= min_cell_span = 4) enclosing an
  // open central stdcell core [200, 1800] x [200, 1800], with a narrow 20-dbu gap on the left
  // so source at (220, 1000) drives sinks inside the central bay across multiple repeater stages.
  ClusterFixture fixture({220, 1000}, 4U, 2000, 4);
  auto& input = fixture.input;
  input.max_cap_pf = 0.08;
  input.source.cap_limit_pf = 0.08;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.4, .capacitance_per_um_pf = 0.002, .timing_capacitance_per_um_pf = 0.002};
  const std::vector<icts::Rect<int>> ring_macros{{0, 0, 2000, 200}, {0, 1800, 2000, 2000}, {0, 202, 200, 1798}, {1800, 202, 2000, 1798}};
  for (const auto& box : ring_macros) {
    input.placement.footprints.push_back({box, true});
    input.placement.blockages.push_back({.bounds = box, .soft = false, .max_density = std::nullopt});
  }
  // Place a small interior macro obstacle in the middle of the open core to force buffered leg
  // evaluation and escape-corner routing INSIDE the ring's central channel.
  const icts::Rect<int> inner_pillar{900, 880, 1100, 1120};
  input.placement.footprints.push_back({inner_pillar, true});
  input.placement.blockages.push_back({.bounds = inner_pillar, .soft = false, .max_density = std::nullopt});
  for (const auto& box : ring_macros) {
    const icts::ClockWireRect wire_box{box.get_min_x(), box.get_min_y(), box.get_max_x(), box.get_max_y()};
    input.obstructions.vertical_blocked.push_back(wire_box);
    input.obstructions.horizontal_blocked.push_back(wire_box);
  }
  const icts::ClockWireRect pillar_box{inner_pillar.get_min_x(), inner_pillar.get_min_y(), inner_pillar.get_max_x(), inner_pillar.get_max_y()};
  input.obstructions.vertical_blocked.push_back(pillar_box);
  input.obstructions.horizontal_blocked.push_back(pillar_box);

  fixture.addLoad({1600, 960});
  fixture.addLoad({1620, 960});
  fixture.addLoad({1600, 1040});
  fixture.addLoad({1620, 1040});

  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const auto obstacles = icts::clustering::CollectMacroEscapeObstacles(input.placement, *timing);
  EXPECT_FALSE(std::ranges::any_of(obstacles, [](const auto& box) { return box.contains(Point<int>{600, 1000}); }));

  ClusterSynthMetrics metrics;
  const auto built = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(built.summary.success) << "Root closure failed inside perimeter-ring macro bay: " << built.summary.failure_reason;
  EXPECT_FALSE(built.output.inserted_insts.empty());
  const icts::Rect<int> open_core{200, 200, 1800, 1800};
  for (const auto& inst : built.output.inserted_insts) {
    ASSERT_NE(inst, nullptr);
    EXPECT_TRUE(open_core.contains(inst->get_location()))
        << "Buffer escaped outside central open core to (" << inst->get_location().get_x() << ", " << inst->get_location().get_y() << ")";
  }
  // Direct Manhattan distance is ~140 um; with a clean route around the 24-um pillar inside the
  // central bay, total wirelength must stay well below a perimeter-detour blowup.
  EXPECT_LT(metrics.routed_wirelength_um, 280.0);
}

}  // namespace
