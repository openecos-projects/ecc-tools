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
/** @file UnifiedOptTest.cc @brief Local clock optimization and electrical regression cases. */
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "config/Config.hh"
#include "constraints/TimingConstraints.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "idm.h"
#include "io/Wrapper.hh"
#include "json.hpp"
#include "liberty/Lib.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/clustering/ClusterSynthesizer.hh"
#include "synthesis/optimization/ClockEvalState.hh"
#include "synthesis/optimization/ClockOptimizer.hh"
#include "synthesis/optimization/ClockTreeModel.hh"
#include "synthesis/realization/BufferInsertion.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "timing/FastSTADmpCeff.hh"
#include "toolkit/io/TestArtifactIO.hh"

namespace icts::optimization {
namespace {

TEST(UnifiedOpt, RoutedHeadroomDependsOnWireShareSpanAndLocalParasitics)
{
  icts::NetParasitics trunk{.wirelength_um = 300.0,
                            .physical_load_pf = 0.12,
                            .remaining_coupling = {.vertical_pf = 0.01, .coplanar_pf = 0.01},
                            .via_cap_pf = 0.004,
                            .occupied_sidewall_cap_pf = 0.006};
  const auto cap = trunk.fullTrackLoadPf();
  const auto projected = trunk.projectedTrunkLoadPf(0.02, 290.0, 0.15);
  EXPECT_GT(projected, 0.15);
  EXPECT_LT(trunk.projectedTrunkLoadPf(0.02, 100.0, 0.15), projected);
  EXPECT_DOUBLE_EQ(trunk.projectedTrunkLoadPf(0.08, 290.0, 0.15), cap);

  auto short_wire = trunk;
  short_wire.wirelength_um = 35.0;
  short_wire.physical_load_pf = 0.04;
  EXPECT_DOUBLE_EQ(short_wire.projectedTrunkLoadPf(0.02, 35.0, 0.15), short_wire.fullTrackLoadPf());

  auto open_route = trunk;
  open_route.occupied_sidewall_cap_pf = 0.0;
  open_route.via_cap_pf = 0.0;
  EXPECT_LT(open_route.projectedTrunkLoadPf(0.02, 290.0, 0.15), projected);
}

TEST(UnifiedOpt, RejectedClockReconnectRestoresLoadOwnershipAndOrder)
{
  Net first("first");
  Net second("second");
  Pin driver_a("driver_a", PinType::kOut, {0, 0});
  Pin driver_b("driver_b", PinType::kOut, {0, 10});
  Pin left("left", PinType::kIn, {10, 0});
  Pin middle("middle", PinType::kIn, {20, 0});
  Pin right("right", PinType::kIn, {30, 0});
  topology::ConnectNet({.net = &first, .driver = &driver_a, .sinks = {&middle, &left}});
  topology::ConnectNet({.net = &second, .driver = &driver_b, .sinks = {&right}});
  {
    ClockPlacementJournal journal;
    journal.record(first);
    journal.record(second);
    topology::ReconnectExistingNet({.net = &first, .driver = &driver_a, .sinks = {}});
    topology::ReconnectExistingNet({.net = &second, .driver = &driver_b, .sinks = {}});
    topology::ConnectNet({.net = &first, .driver = &driver_a, .sinks = {&right}});
    topology::ConnectNet({.net = &second, .driver = &driver_b, .sinks = {&left, &middle}});
    journal.record(first);
    EXPECT_EQ(right.get_net(), &first);
    EXPECT_EQ(middle.get_net(), &second);
  }
  EXPECT_EQ(first.get_loads(), (std::vector<Pin*>{&middle, &left}));
  EXPECT_EQ(second.get_loads(), (std::vector<Pin*>{&right}));
  EXPECT_EQ(left.get_net(), &first);
  EXPECT_EQ(middle.get_net(), &first);
  EXPECT_EQ(right.get_net(), &second);
}

TEST(UnifiedOpt, MaterializedClockSlewUsesTheTighterClockAndPinLimits)
{
  const auto library
      = (std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "data_manager/adapter/fast_sta/FastSTAContracts.lib").string();
  dmInst->get_config().set_lib_paths({library});
  ASSERT_TRUE(dmInst->readLib({library}));
  Wrapper wrapper;
  auto* cell = wrapper.findLibertyCell("SEQ");
  ASSERT_NE(cell, nullptr);
  auto* loose = cell->get_cell_port_or_port_bus("CLK");
  auto* tight = cell->get_cell_port_or_port_bus("D");
  ASSERT_NE(loose, nullptr);
  ASSERT_NE(tight, nullptr);
  loose->set_port_slew_limit(idb::AnalysisMode::kMax, 0.8);
  tight->set_port_slew_limit(idb::AnalysisMode::kMax, 0.1);

  Pin source("clk", PinType::kIn, {0, 0}, nullptr, nullptr, true);
  Inst receiver("receiver", "SEQ", InstType::kFlipFlop, {1000, 0});
  Pin loose_pin("CLK", PinType::kIn, {1000, 0}, &receiver);
  Pin tight_pin("D", PinType::kIn, {2000, 0}, &receiver);
  Design design;
  auto* net = design.makeNet("root");
  net->set_driver(&source);
  net->set_loads({&loose_pin, &tight_pin});
  auto* clock = design.makeClock("clock", "root");
  clock->set_clock_period_ns(1.0);
  clock->set_clock_source(&source);
  clock->set_clock_source_net(net);
  clock->add_load(&loose_pin);
  clock->add_load(&tight_pin);
  clock->add_net(net);
  const FastStaClockRouteGeometry route{
      .design_dbu_per_um = 1000,
      .clock_nets
      = {{.net_name = "root",
          .routed_segments = {{.begin = {0, 0}, .end = {1000, 0}, .resistance_ohm = 10, .capacitance_pf = 0.01, .electrical_values_valid = true},
                              {.begin = {1000, 0}, .end = {2000, 0}, .resistance_ohm = 10, .capacitance_pf = 0.01, .electrical_values_valid = true}}}}};
  ASSERT_DOUBLE_EQ(wrapper.queryLibertyPinSlewLimit(&loose_pin).value_or(0.0), 0.8);
  for (const bool declared : {false, true}) {
    SCOPED_TRACE(declared);
    FastSTA sta;
    FastStaEnvironment environment{.wrapper = &wrapper,
                                   .dbu_per_um = 1000,
                                   .routing_layer = 1,
                                   .root_input_slew_ns = 0.3,
                                   .max_cap_pf = 0.15,
                                   .max_fanout_count = 8U,
                                   .max_buf_tran_ns = declared ? 0.5 : 0.2,
                                   .max_sink_tran_ns = declared ? 0.5 : 0.2};
    if (declared) {
      environment.sdc_clock_transitions_ns = std::map{std::pair{clock->get_clock_name(), 0.2}};
    }
    sta.bindEnvironment(environment);
    const auto result = sta.buildContext({.clock = clock, .route_geometry = &route, .require_power = false});
    if (!result.context_id) {
      FAIL() << result.failure_reason;
    }
    const auto graph = sta.collectClockGraph(*result.context_id);
    ASSERT_TRUE(graph);
    ClockOptContext facts{};
    const auto eval_state = EvaluateClockState(design, *clock, wrapper, facts, sta, *result.context_id, 0.2, {0.5, 0.5});
    ASSERT_TRUE(eval_state);
    EXPECT_EQ(eval_state->violations.slew, declared ? 1U : 2U);
    for (const auto& [pin, expected_max, expected_budget, expected_violated] :
         {std::tuple{&loose_pin, declared ? 0.5 : 0.2, declared ? 0.2 : 0.2, true}, std::tuple{&tight_pin, 0.1, 0.1, true}}) {
      const auto name = Design::getPinFullName(pin);
      const auto point = std::ranges::find(graph->nodes, name, &FastStaClockGraphNode::name);
      ASSERT_NE(point, graph->nodes.end());
      const auto status = sta.querySlewStatus(*result.context_id, point->id);
      ASSERT_TRUE(status);
      EXPECT_DOUBLE_EQ(status->max_slew_ns, expected_max);
      EXPECT_DOUBLE_EQ(status->clock_slew_budget_ns, expected_budget);
      EXPECT_GT(status->slew_ns, expected_budget);
      EXPECT_EQ(status->violated, pin == &loose_pin ? !declared : expected_violated);
      const auto branch = std::ranges::find(eval_state->branches, name, &Branch::inputPinName);
      ASSERT_NE(branch, eval_state->branches.end());
      EXPECT_DOUBLE_EQ(branch->inputData().input_limit_ns, expected_max);
    }
  }
}

TEST(UnifiedOpt, MaterializedElectricalRejectsAReplacementSlewViolationAtEqualCount)
{
  ClockEvalState before;
  before.violations.slew = 2U;
  before.violations.diagnostics = {{.kind = "slew", .net = "trunk", .pin = "a", .measured = 0.502, .limit = 0.5},
                                   {.kind = "slew", .net = "trunk", .pin = "b", .measured = 0.501, .limit = 0.5}};
  auto after = before;
  after.violations.diagnostics.back().pin = "c";
  EXPECT_FALSE(PreservesMaterializedElectrical(before, after));
  --after.violations.slew;
  after.violations.diagnostics.erase(after.violations.diagnostics.begin());
  EXPECT_FALSE(PreservesMaterializedElectrical(before, after));
  after.violations.diagnostics.front().pin = "a";
  EXPECT_TRUE(AcceptElectricalRepair(before, after));
}

TEST(UnifiedOpt, ElectricalRepairRequiresStrictlyDecreasingNormalizedExcessAtEqualCount)
{
  ClockEvalState start;
  start.violations.cap = 1U;
  start.violations.slew = 1U;
  start.full_track_violations = 1U;
  start.projected_slew_violations = 1U;
  start.violations.diagnostics = {{.kind = "full_track_cap", .net = "supply", .pin = "Q", .measured = 0.125, .limit = 0.10},
                                  {.kind = "projected_slew", .net = "fork", .pin = "Y", .measured = 0.60, .limit = 0.50}};
  auto step = start;
  step.violations.diagnostics[1].measured = 0.55;
  ASSERT_TRUE(AcceptElectricalRepair(start, step));
  EXPECT_FALSE(AcceptElectricalRepair(step, start));
  EXPECT_FALSE(AcceptElectricalRepair(step, step));
  auto next = step;
  next.violations.diagnostics.front().measured = 0.11;
  next.violations.diagnostics.back().measured = 0.58;
  EXPECT_TRUE(AcceptElectricalRepair(step, next));
  EXPECT_FALSE(AcceptElectricalRepair(next, step));
  std::ranges::reverse(next.violations.diagnostics);
  auto permuted = next;
  std::ranges::reverse(permuted.violations.diagnostics);
  EXPECT_FALSE(AcceptElectricalRepair(permuted, next));
  next.violations.diagnostics.front().pin = "other";
  EXPECT_FALSE(AcceptElectricalRepair(step, next));
  next = step;
  next.violations.diagnostics.clear();
  EXPECT_FALSE(AcceptElectricalRepair(step, next));
  next = step;
  next.violations.diagnostics.back().limit = 0.0;
  EXPECT_FALSE(AcceptElectricalRepair(start, next));
}

TEST(UnifiedOpt, ProjectedRepairCannotTradeAwayNativeElectricalSafety)
{
  ClockEvalState before;
  before.violations.cap = 3U;
  before.native_violations[0] = 1U;
  before.full_track_violations = 3U;
  auto after = before;
  --after.violations.cap;
  --after.full_track_violations;
  EXPECT_TRUE(AcceptElectricalRepair(before, after));
  ++after.native_violations[0];
  EXPECT_FALSE(AcceptElectricalRepair(before, after));

  before.violations.slew = 1U;
  before.native_violations[1] = 1U;
  after = before;
  --after.violations.cap;
  --after.full_track_violations;
  --after.native_violations[1];
  ++after.projected_slew_violations;
}

TEST(UnifiedOpt, MaterializedElectricalAcceptanceKeepsPartialRepairAndPreventsRegression)
{
  ClockEvalState before;
  before.endpoints = {.min = {0.0, 0.0, 0.1, 0.1}, .max = {0.0, 0.0, 0.3, 0.3}, .valid = 12U, .endpoints = 2U};
  before.area_um2 = 10.0;
  before.editable_subtrees = {{.root_instance = "root", .skew_ns = 0.2}};
  auto after = before;
  after.area_um2 = 9.0;
  after.endpoints.min[2] = after.endpoints.min[3] = 0.2;
  after.editable_subtrees.front().skew_ns = 0.1;
  const auto accepts_optimizations = [](const ClockEvalState& from, const ClockEvalState& to) {
    return AcceptAreaBudgetedDelayReduction(from, to, from.area_um2) && AcceptSkewBalance(from, to) && AcceptEditableSubtreeSkewBalance(from, to, 0.08)
           && AcceptAreaRecovery(from, to, from.endpoints.latest(), 0.08) && AcceptFinalAreaRecovery(from, to, 0.08);
  };
  EXPECT_TRUE(accepts_optimizations(before, after));
  after.violations.slew = 1U;
  EXPECT_FALSE(PreservesMaterializedElectrical(before, after));
  EXPECT_FALSE(AcceptElectricalRepair(before, after));
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(before, after, before.area_um2));
  EXPECT_FALSE(AcceptSkewBalance(before, after));
  EXPECT_FALSE(AcceptEditableSubtreeSkewBalance(before, after, 0.08));
  EXPECT_FALSE(AcceptAreaRecovery(before, after, before.endpoints.latest(), 0.08));
  EXPECT_FALSE(AcceptFinalAreaRecovery(before, after, 0.08));

  before.violations.slew = 3U;
  EXPECT_TRUE(AcceptElectricalRepair(before, after));
  EXPECT_TRUE(accepts_optimizations(before, after));
  auto retained = after;
  before = retained;
  after.area_um2 -= 1.0;
  after.endpoints.min[2] = after.endpoints.min[3] = 0.25;
  after.editable_subtrees.front().skew_ns = 0.05;
  EXPECT_TRUE(accepts_optimizations(before, after));
  ++after.violations.slew;
  EXPECT_FALSE(PreservesMaterializedElectrical(before, after));
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(before, after, before.area_um2));
  EXPECT_FALSE(AcceptSkewBalance(before, after));
  EXPECT_FALSE(AcceptEditableSubtreeSkewBalance(before, after, 0.08));
  EXPECT_FALSE(AcceptAreaRecovery(before, after, before.endpoints.latest(), 0.08));
  EXPECT_FALSE(AcceptFinalAreaRecovery(before, after, 0.08));

  after = retained;
  after.violations.slew = 0U;
  after.full_track_violations = 1U;
  EXPECT_FALSE(AcceptElectricalRepair(retained, after));
  after.full_track_violations = 0U;
  --after.endpoints.endpoints;
  EXPECT_FALSE(AcceptElectricalRepair(retained, after));
  after.endpoints.endpoints = retained.endpoints.endpoints;
  after.endpoints.valid = 4U;
  EXPECT_FALSE(AcceptElectricalRepair(retained, after));
}

constexpr double kTolerance = 1e-6;
constexpr std::array kTransitions{FastStaTransition::kRise, FastStaTransition::kFall};

auto makeMaster(std::string name, double area, double delay, double cap = 0.010) -> DriverMaster
{
  FastStaLibertyCell cell{
      .cell_master = std::move(name),
      .input_port = "A",
      .output_port = "Y",
      .input_cap_pf = cap,
      .output_cap_limit_pf = 0.2,
      .input_slew_limit_ns = 0.5,
      .output_slew_limit_ns = 0.5,
      .area_um2 = area,
      .timing_arcs = {},
  };
  cell.timing_arc.positive_unate = true;
  for (const auto transition : kTransitions) {
    const std::vector<FastStaLibertyAxis> axes{{FastStaLibertyAxisKind::kInputSlew, {0.0, 0.5}}, {FastStaLibertyAxisKind::kOutputLoad, {0.0, 0.2}}};
    cell.timing_arc.delay_tables.push_back(
        {.kind = FastStaLibertyTableKind::kCellDelay, .transition = transition, .axes = axes, .values = {delay, delay, delay, delay}});
    cell.timing_arc.slew_tables.push_back(
        {.kind = FastStaLibertyTableKind::kOutputSlew, .transition = transition, .axes = axes, .values = {0.05, 0.05, 0.05, 0.05}});
  }
  return {.liberty = std::move(cell),
          .geometry = {.width_dbu = 4,
                       .height_dbu = 4,
                       .input_offset_dbu = {1, 1},
                       .output_offset_dbu = {3, 1},
                       .site_name = "site",
                       .symmetry_x = true,
                       .symmetry_y = true}};
}

auto placement() -> CellPlacementEnvironment
{
  return {.core = {0, 0, 22000, 200},
          .rows = {{.name = "row",
                    .site_name = "site",
                    .origin = {0, 100},
                    .count_x = 5500,
                    .count_y = 1,
                    .pitch_x_dbu = 4,
                    .pitch_y_dbu = 4,
                    .site_width_dbu = 4,
                    .site_height_dbu = 4}},
          .placed_instances = {},
          .reserved_rects = {},
          .fence_regions = {},
          .blockages = {},
          .input_instance_names = {}};
}

auto signal(double arrival) -> Signal
{
  return {.arrival = {arrival, arrival, arrival, arrival}, .slew = {0.05, 0.05, 0.05, 0.05}, .falling = {false, true, false, true}, .valid = 15U};
}

class TreeFixture
{
 public:
  explicit TreeFixture(double resistance = 0.0, double capacitance = 0.0, double target = 0.07)
      : routing({.dbu_per_um = 100, .resistance_per_um_ohm = resistance, .capacitance_per_um_pf = capacitance, .timing_capacitance_per_um_pf = capacitance},
                {}),
        environment{.routing = &routing,
                    .placement = LocalLegalization::prepareCellEnvironment(placement()),
                    .masters = masters,
                    .cap_limit_pf = 0.2,
                    .slew_limit_ns = 0.5,
                    .fanout_limit = 8U,
                    .target_ns = target}
  {
    nodes.emplace_back();
    auto& root = nodes.back();
    root.editDriver().net = "root";
    root.input = root.editDriver().output = {3, 101};
    root.signal = signal(0.0);
    root.editInput().input_limit_ns = root.editDriver().output_limit_ns = 0.5;
    root.editDriver().output_slew = signal(0.0).electricalSlew();
    root.editDriver().cap_limit_pf = 0.2;
    root.editDriver().fanout_limit = 8U;
    root.edit_net = true;
  }

  auto stage(NodeId parent, int x = 3, std::size_t strength = 0U, double additional_delay = 0.0) -> NodeId
  {
    const auto id = nodes.size();
    const auto& master = masters[strength];
    double parent_input_delay = 0.0;
    if (nodes[parent].driverData().cell != nullptr) {
      parent_input_delay = nodes[parent].driverData().cell == &masters[0].liberty ? 0.1 : 0.06;
    }
    const Point<int> origin{x - 3, 100};
    Branch branch;
    branch.editDriver().net = "net_" + std::to_string(id);
    branch.parent = parent;
    branch.editDriver().cell = &master.liberty;
    branch.signal = signal(parent_input_delay + additional_delay);
    branch.input = origin + master.geometry.input_offset_dbu;
    branch.editDriver().output = origin + master.geometry.output_offset_dbu;
    branch.editDriver().placement = LocalLegalization::CellPlacement{.origin = origin, .orientation = CellOrientation::kN, .geometry = master.geometry};
    branch.editInput().pin_cap_pf = master.liberty.input_cap_pf;
    branch.editDriver().cap_limit_pf = master.liberty.output_cap_limit_pf;
    branch.editInput().input_limit_ns = branch.editDriver().output_limit_ns = 0.5;
    branch.editDriver().output_slew = signal(0.0).electricalSlew();
    branch.editDriver().fanout_limit = 8U;
    branch.generated = branch.resize = branch.move = branch.remove = branch.reconnect = branch.edit_net = true;
    nodes.push_back(std::move(branch));
    connect(parent, id);
    return id;
  }

  auto endpoint(NodeId parent, int x = 3, double cap = 0.01, double additional_delay = 0.0) -> NodeId
  {
    const auto id = nodes.size();
    const auto delay = nodes[parent].driverData().cell == &masters[0].liberty ? 0.1 : 0.06;
    Branch terminal;
    terminal.parent = parent;
    terminal.signal = signal(delay + additional_delay);
    terminal.input = {x, 101};
    terminal.editInput().pin_cap_pf = cap;
    terminal.editInput().input_limit_ns = 0.5;
    terminal.endpoint = true;
    terminal.reconnect = true;
    nodes.push_back(std::move(terminal));
    connect(parent, id);
    return id;
  }

  std::array<DriverMaster, 4> masters{makeMaster("weak", 2.0, 0.1), makeMaster("strong", 3.0, 0.06), makeMaster("stronger", 4.0, 0.06),
                                      makeMaster("largest", 5.0, 0.06)};
  icts::RouteEstimator routing;
  ClockOptEnv environment;
  std::vector<Branch> nodes;

 private:
  auto connect(NodeId parent, NodeId child) -> void
  {
    nodes[parent].editDriver().children.push_back(child);
    nodes[parent].editDriver().cap_pf += nodes[child].inputData().pin_cap_pf;
  }
};

TEST(UnifiedOpt, MaterializedReceiverSlewIsolatesTheLoadOfAFixedDriver)
{
  TreeFixture fixture(20.0, 0.0001);
  constexpr double hard_limit = 0.12;
  fixture.environment.slew_limit_ns = hard_limit;
  fixture.environment.masters = std::span(fixture.masters).subspan(1U, 1U);
  for (auto& table : fixture.masters[0].liberty.timing_arc.slew_tables) {
    table.values = {0.04, 0.35, 0.04, 0.35};
  }
  const auto driver = fixture.stage(0U, 1003);
  const auto sink = fixture.endpoint(driver, 9003, 0.035);
  auto& fixed = fixture.nodes[driver];
  fixed.generated = fixed.resize = fixed.move = fixed.remove = false;
  fixed.clock_gate = true;
  fixed.editDriver().output_limit_ns = hard_limit;
  fixture.nodes[sink].editInput().input_limit_ns = hard_limit;
  // The checkpoint identifies a receiver DRV that the local utilization does
  // not expose. The driver is preserved and its output connection is editable.
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto original_load = tree.nodes()[driver].driverData().timing_cap_pf;
  ASSERT_LE(tree.utilization(driver, false), 1.0);
  RepairClockDrv(tree);
  ASSERT_FALSE(tree.changed());
  const std::array violations{sink, sink};
  RepairClockDrv(tree, violations);
  ASSERT_EQ(tree.edits(), 1U);
  ASSERT_EQ(tree.nodes().size(), fixture.nodes.size() + 1U);
  const auto repeater = tree.nodes()[sink].parent;
  ASSERT_TRUE(tree.nodes()[repeater].new_buffer);
  EXPECT_EQ(tree.nodes()[repeater].parent, driver);
  EXPECT_EQ(tree.nodes()[driver].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[driver].driverData().output, fixed.driverData().output);
  EXPECT_LT(tree.nodes()[driver].driverData().timing_cap_pf, original_load);
  EXPECT_LT(ManhattanDbu(tree.nodes()[repeater].input, fixed.driverData().output), ManhattanDbu(tree.nodes()[repeater].input, fixture.nodes[sink].input));
  EXPECT_LT(tree.lateOutputSlew(driver), hard_limit);
  EXPECT_LT(tree.nodes()[sink].signal.electricalSlew().values[2], hard_limit);
  EXPECT_LE(tree.utilization(repeater, false), 1.0);
}

class OptimizationCheckpointTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    using icts_test::toolkit::io::WriteTextArtifact;
    _dir = icts_test::toolkit::io::PrepareCleanOutputDir(icts_test::toolkit::io::ResolveOutputDir() / "optimization_edit_counts");
    ASSERT_TRUE(WriteTextArtifact(_dir / "tech.lef", R"lef(VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.10 ;
  WIDTH 0.05 ;
  RESISTANCE RPERSQ 0.10 ;
  CAPACITANCE CPERSQDIST 0.001 ;
  EDGECAPACITANCE 0.00004 ;
END M1
LAYER V1
  TYPE CUT ;
  RESISTANCE 12.0 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.10 ;
  WIDTH 0.05 ;
  RESISTANCE RPERSQ 0.10 ;
  CAPACITANCE CPERSQDIST 0.001 ;
  EDGECAPACITANCE 0.00004 ;
END M2
VIA M1_M2 DEFAULT
  RESISTANCE 1.0 ;
  LAYER M1 ;
    RECT -0.025 -0.025 0.025 0.025 ;
  LAYER V1 ;
    RECT -0.010 -0.010 0.010 0.010 ;
  LAYER M2 ;
    RECT -0.025 -0.025 0.025 0.025 ;
END M1_M2
SITE core_site
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END core_site
END LIBRARY
)lef"));
    std::string cells = "VERSION 5.8 ;\n";
    for (const auto* name : {"GOODBUF", "CAPTIGHTBUF", "CAPLOOSEBUF", "CAPFINALBUF", "SEQ", "SEQ_HEAVY"}) {
      const std::string_view master{name};
      const auto width = master == "CAPFINALBUF" ? "3" : master == "CAPLOOSEBUF" ? "2" : master == "CAPTIGHTBUF" ? "1.5" : "1";
      cells += "MACRO " + std::string{name} + "\n  CLASS CORE ;\n  ORIGIN 0 0 ;\n  SIZE " + width + R"lef( BY 1 ;
  SYMMETRY X Y ;
  SITE core_site ;
)lef";
      const bool sequential = std::string_view{name}.starts_with("SEQ");
      cells += sequential ? "  PIN CLK\n" : "  PIN A\n";
      cells += R"lef(    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.05 0.45 0.15 0.55 ;
    END
)lef";
      cells += sequential ? "  END CLK\n" : R"lef(  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.85 0.45 0.95 0.55 ;
    END
  END Y
)lef";
      cells += "END " + std::string{name} + '\n';
    }
    ASSERT_TRUE(WriteTextArtifact(_dir / "cells.lef", cells + "END LIBRARY\n"));
    ASSERT_TRUE(WriteTextArtifact(_dir / "design.def", R"def(VERSION 5.8 ;
DESIGN checkpoint ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 4000 ) ;
ROW row0 core_site 0 0 N DO 20 BY 1 STEP 1000 0 ;
ROW row1 core_site 0 1000 N DO 20 BY 1 STEP 1000 0 ;
TRACKS X 0 DO 201 STEP 100 LAYER M1 M2 ;
TRACKS Y 0 DO 41 STEP 100 LAYER M1 M2 ;
COMPONENTS 2 ;
- sink SEQ + PLACED ( 10000 0 ) N ;
- heavy SEQ_HEAVY + PLACED ( 14000 0 ) N ;
END COMPONENTS
PINS 1 ;
- clk + NET root + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -25 -25 ) ( 25 25 ) + PLACED ( 100 500 ) N ;
END PINS
NETS 1 ;
- root ( PIN clk ) ( sink CLK ) ( heavy CLK ) + USE CLOCK ;
END NETS
END DESIGN
)def"));
    ASSERT_TRUE(WriteTextArtifact(_dir / "clock.sdc", "create_clock -name clock -period 1 [get_ports clk]\n"));
    dmInst->reset();
    ASSERT_TRUE(dmInst->readLef({(_dir / "tech.lef").string()}, true));
    ASSERT_TRUE(dmInst->readLef({(_dir / "cells.lef").string()}, false));
    ASSERT_TRUE(dmInst->readDef((_dir / "design.def").string()));
    for (const auto* sink : {"sink", "heavy"}) {
      dmInst->get_idb_design()->get_instance_list()->find_instance(sink)->set_as_flip_flop_flag();
    }
  }

  enum class Scenario
  {
    kSizing,
    kBatchRejected,
    kRepairRetained,
    kRepairEqualDrv,
    kRepairPartial,
    kRepairRejected,
    kCascadedSlewRepair,
    kPartialThenLegal,
    kRefinement
  };

  void initialize(Scenario scenario = Scenario::kSizing, bool independent_clocks = false)
  {
    using icts_test::toolkit::io::WriteTextArtifact;
    const bool reject_batch = scenario == Scenario::kBatchRejected;
    const bool cascade = scenario == Scenario::kCascadedSlewRepair || scenario == Scenario::kPartialThenLegal;
    const bool repair = scenario == Scenario::kRepairRetained || scenario == Scenario::kRepairEqualDrv || scenario == Scenario::kRepairPartial
                        || scenario == Scenario::kRepairRejected || cascade;
    const bool refine = scenario == Scenario::kRefinement;
    const bool tighten_materialized_slew = scenario != Scenario::kSizing;
    std::vector<const char*> masters = repair || reject_batch ? std::vector{"GOODBUF", "CAPTIGHTBUF", "CAPLOOSEBUF"} : std::vector{"GOODBUF", "CAPLOOSEBUF"};
    if (cascade) {
      masters.push_back("CAPFINALBUF");
    }
    const nlohmann::json config{{"root_input_slew", 0.02}, {"max_cap", 0.5},  {"max_buf_tran", tighten_materialized_slew ? 0.06 : 0.2},
                                {"max_sink_tran", 0.2},    {"max_fanout", 8}, {"routing_layer", {1}},
                                {"buffer_type", masters}};
    ASSERT_TRUE(WriteTextArtifact(_dir / "cts.json", config.dump()));
    const auto lib_dir = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "data_manager/adapter/fast_sta";
    std::ifstream cap_models(lib_dir / "FastSTACapLimits.lib");
    ASSERT_TRUE(cap_models.good());
    std::string cap_lib((std::istreambuf_iterator<char>(cap_models)), {});
    std::ifstream contracts_models(lib_dir / "FastSTAContracts.lib");
    ASSERT_TRUE(contracts_models.good());
    std::string contracts_lib((std::istreambuf_iterator<char>(contracts_models)), {});
    contracts_lib.insert(contracts_lib.rfind('}'), R"lib(
  cell(SEQ_HEAVY) {
    area : 1;
    ff(IQ, IQN) { clocked_on : "CLK"; next_state : "D"; }
    pin(CLK) { direction : input; clock : true; capacitance : 0.10; max_transition : 1; }
  }
)lib");
    const auto replace_after = [](std::string& models, std::string_view master, std::string_view old_text, std::string_view new_text) {
      const auto cell = models.find(master);
      ASSERT_NE(cell, std::string::npos);
      const auto offset = models.find(old_text, cell);
      const auto next_cell = models.find("  cell(", cell + master.size());
      ASSERT_LT(offset, next_cell);
      models.replace(offset, old_text.size(), new_text);
    };
    if (repair || reject_batch) {
      // The fast intermediate master is within the editor's slew limit
      // and outside the materialized slew limit.
      replace_after(cap_lib, "cell(CAPTIGHTBUF)", R"(values("0.01, 0.02", "0.02, 0.03"))", R"(values("0.005, 0.005", "0.005, 0.005"))");
      replace_after(cap_lib, "cell(CAPTIGHTBUF)", R"(values("0.02, 0.04", "0.03, 0.05"))", R"(values("0.005, 0.005", "0.005, 0.005"))");
      replace_after(cap_lib, "cell(CAPTIGHTBUF)", R"(values("0.04, 0.06", "0.05, 0.07"))", R"(values("0.08, 0.09", "0.08, 0.09"))");
    }
    if (repair) {
      // The intermediate resize resolves the incumbent cap violation and
      // leaves one slew violation for the materialized repair pass.
      replace_after(contracts_lib, "cell(GOODBUF)", "max_capacitance : 1;", "max_capacitance : 0.005;");
    }
    if (reject_batch || scenario == Scenario::kRepairEqualDrv) {
      replace_after(contracts_lib, "cell(GOODBUF)", R"(values("0.08, 0.08", "0.08, 0.08"))", R"(values("0.04, 0.04", "0.04, 0.04"))");
    }
    if (cascade) {
      // The tighter receiver limit is satisfied by the first repair. The
      // second resize is needed to meet the driver's materialized limit.
      const auto start = cap_lib.find("  cell(CAPLOOSEBUF)");
      auto cell = cap_lib.substr(start, cap_lib.rfind('}') - start);
      cell.replace(cell.find("CAPLOOSEBUF"), std::string_view{"CAPLOOSEBUF"}.size(), "CAPFINALBUF");
      cap_lib.insert(cap_lib.rfind('}'), cell);
      replace_after(cap_lib, "cell(CAPFINALBUF)", R"(values("0.04, 0.06", "0.05, 0.07"))", R"(values("0.055, 0.055", "0.055, 0.055"))");
      replace_after(cap_lib, "cell(CAPFINALBUF)", R"(values("0.01, 0.02", "0.02, 0.03"))", R"(values("0.07, 0.07", "0.07, 0.07"))");
      replace_after(cap_lib, "cell(CAPFINALBUF)", R"(values("0.02, 0.04", "0.03, 0.05"))", R"(values("0.07, 0.07", "0.07, 0.07"))");
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", R"(values("0.04, 0.06", "0.05, 0.07"))", R"(values("0.062, 0.062", "0.062, 0.062"))");
    }
    if (scenario == Scenario::kRepairRejected) {
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", R"(values("0.04, 0.06", "0.05, 0.07"))", R"(values("0.09, 0.10", "0.09, 0.10"))");
    }
    if (scenario == Scenario::kRepairPartial) {
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", R"(values("0.04, 0.06", "0.05, 0.07"))", R"(values("0.065, 0.075", "0.065, 0.075"))");
    }
    if (refine) {
      // Keep the two paths equally critical before final area recovery.
      for (const auto* name : {"M1", "M2"}) {
        auto* layer = dynamic_cast<idb::IdbLayerRouting*>(dmInst->get_idb_layout()->get_layers()->find_layer(name));
        ASSERT_NE(layer, nullptr);
        layer->set_resistance(0.00001);
      }
      // Both downsizes have the same delay and input capacitance as their
      // incumbents. The cheaper master's slew exceeds the materialized
      // limit only on the heavily loaded branch.
      replace_after(contracts_lib, "cell(GOODBUF)", "capacitance : 0; max_transition : 0.06;", "capacitance : 0.02;");
      replace_after(contracts_lib, "cell(GOODBUF)", "max_capacitance : 1;", "max_capacitance : 1; max_transition : 0.06;");
      replace_after(contracts_lib, "cell(GOODBUF)", R"(values("0.1, 0.1", "0.1, 0.1"))", R"(values("0.04, 0.04", "0.04, 0.04"))");
      replace_after(contracts_lib, "cell(GOODBUF)", R"(values("0.2, 0.2", "0.2, 0.2"))", R"(values("0.04, 0.04", "0.04, 0.04"))");
      replace_after(contracts_lib, "lu_table_template(delay)", R"(index_2("0, 1"))", R"(index_2("0, 0.12"))");
      replace_after(contracts_lib, "cell(GOODBUF)", R"(values("0.08, 0.08", "0.08, 0.08"))", R"(values("0.0364, 0.08", "0.0364, 0.08"))");
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", "max_capacitance : 2;", "max_capacitance : 0.11;");
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", R"(values("0.01, 0.02", "0.02, 0.03"))", R"(values("0.04, 0.04", "0.04, 0.04"))");
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", R"(values("0.02, 0.04", "0.03, 0.05"))", R"(values("0.04, 0.04", "0.04, 0.04"))");
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", R"(values("0.02, 0.03", "0.03, 0.04"))", R"(values("0.04, 0.04", "0.04, 0.04"))");
      replace_after(cap_lib, "cell(CAPLOOSEBUF)", R"(values("0.04, 0.06", "0.05, 0.07"))", R"(values("0.04, 0.04", "0.04, 0.04"))");
    }
    ASSERT_TRUE(WriteTextArtifact(_dir / "caps.lib", cap_lib));
    ASSERT_TRUE(WriteTextArtifact(_dir / "contracts.lib", contracts_lib));
    dmInst->get_config().set_lib_paths({(_dir / "caps.lib").string(), (_dir / "contracts.lib").string()});
    dmInst->get_config().set_sdc_path((_dir / "clock.sdc").string());
    dmInst->get_config().set_routing_layer_1st("M1");
    if (independent_clocks) {
      std::ifstream def_file(_dir / "design.def");
      std::string def((std::istreambuf_iterator<char>(def_file)), {});
      def.replace(def.find("heavy SEQ_HEAVY"), std::string_view("heavy SEQ_HEAVY").size(), "heavy SEQ");
      def.replace(def.find("PINS 1"), std::string_view("PINS 1").size(), "PINS 2");
      def.insert(def.find("END PINS"), "- clk_other + NET other + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -25 -25 ) ( 25 25 ) + PLACED ( 100 1500 ) N ;\n");
      def.replace(def.find("NETS 1"), std::string_view("NETS 1").size(), "NETS 2");
      def.erase(def.find(" ( heavy CLK )"), std::string_view(" ( heavy CLK )").size());
      def.insert(def.find("END NETS"), "- other ( PIN clk_other ) ( heavy CLK ) + USE CLOCK ;\n");
      ASSERT_TRUE(WriteTextArtifact(_dir / "independent.def", def));
      dmInst->reset();
      ASSERT_TRUE(dmInst->readLef({(_dir / "tech.lef").string()}, true));
      ASSERT_TRUE(dmInst->readLef({(_dir / "cells.lef").string()}, false));
      ASSERT_TRUE(dmInst->readDef((_dir / "independent.def").string()));
      dmInst->get_config().set_lib_paths({(_dir / "caps.lib").string(), (_dir / "contracts.lib").string()});
      dmInst->get_config().set_sdc_path((_dir / "clock.sdc").string());
      dmInst->get_config().set_routing_layer_1st("M1");
      for (const auto* sink : {"sink", "heavy"}) {
        dmInst->get_idb_design()->get_instance_list()->find_instance(sink)->set_as_flip_flop_flag();
      }
      ASSERT_TRUE(WriteTextArtifact(_dir / "clock.sdc",
                                    "create_clock -name clock -period 1 [get_ports clk]\n"
                                    "create_clock -name other_clock -period 1 [get_ports clk_other]\n"));
    }
    DataManager::initInst();
    const auto status = CTSDM.input({.config_file = (_dir / "cts.json").string(), .work_dir = _dir.string()});
    ASSERT_TRUE(status.ok()) << status.message;
    if (tighten_materialized_slew) {
      // FastSTA retains the limit bound at input. Price new masters with a
      // looser editor limit to exercise materialized rejection and repair.
      CTSDM.getConfig().set_max_buf_tran(0.2);
      if (scenario == Scenario::kCascadedSlewRepair) {
        auto* receiver = CTSDM.getWrapper().findLibertyCell("SEQ")->get_cell_port_or_port_bus("CLK");
        ASSERT_NE(receiver, nullptr);
        receiver->set_port_slew_limit(idb::AnalysisMode::kMax, 0.075);
      }
    }
  }

  void TearDown() override
  {
    DataManager::destroyInst();
    dmInst->reset();
  }

  auto prepare(std::unique_ptr<Design>& design, ClockLayout& layout, bool split_sinks = false, const char* initial_master = "GOODBUF") -> void
  {
    design = CTSDM.cloneDesign();
    ASSERT_EQ(design->get_clocks().size(), 1U);
    ASSERT_EQ(design->get_clocks().front()->get_clock_source_net()->get_loads().size(), 2U);
    ASSERT_NO_FATAL_FAILURE(prepareClock(*design, layout, 0U, split_sinks, initial_master));
    ASSERT_TRUE(design->rebuildClockDAG());
    ASSERT_TRUE(ClockLayoutProjection::refreshNetGeometry(layout, *design).ok());
  }

  auto prepareClock(Design& design, ClockLayout& layout, std::size_t index, bool split_sinks = false, const char* initial_master = "GOODBUF") -> void
  {
    auto* clock = design.get_clocks().at(index);
    auto* root = clock->get_clock_source_net();
    const auto sinks = root->get_loads();
    ASSERT_FALSE(sinks.empty());
    layout.set_design_dbu_per_um(1000);
    auto& clock_layout = layout.ensureClock(clock->get_clock_name(), clock->get_clock_net_name(), index);
    const auto add_net = [&](const Net& net, LayoutNetRole role) {
      layout.addNet({.clock_name = clock->get_clock_name(), .net_name = net.get_name(), .role = role, .routed_segments = {}, .flyline_segments = {}});
    };
    add_net(*root, LayoutNetRole::kClockSource);
    const auto add_buffer = [&](const std::string& name, const std::string& master, int x, const std::vector<Pin*>& loads) {
      auto* buffer = design.commitInst(std::make_unique<Inst>(name, master, InstType::kBuffer, Point<int>{x, 0}));
      buffer->set_placement_status(PlacementStatus::kPlaced);
      buffer->set_master_pin_geometry(CellOrientation::kN);
      auto* input = design.commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{x + 100, 500}, buffer));
      auto* output = design.commitPin(std::make_unique<Pin>("Y", PinType::kOut, Point<int>{x + 900, 500}, buffer));
      buffer->set_pins({input, output});
      auto* leaf = design.makeNet(name + "_leaf");
      leaf->set_driver(output);
      output->set_net(leaf);
      leaf->set_loads(loads);
      for (auto* load : loads) {
        load->set_net(leaf);
      }
      input->set_net(root);
      clock->add_net(leaf);
      EXPECT_TRUE(clock->addPropagationArc({.inst = buffer, .input_pin = input, .output_pin = output}).ok());
      add_net(*leaf, LayoutNetRole::kDownstream);
      clock_layout.insts.push_back({.clock_name = clock->get_clock_name(),
                                    .inst_name = name,
                                    .cell_master = master,
                                    .origin = buffer->get_location(),
                                    .width_dbu = master == "CAPLOOSEBUF"   ? 2000
                                                 : master == "CAPTIGHTBUF" ? 1500
                                                                           : 1000,
                                    .height_dbu = 1000,
                                    .role = LayoutInstRole::kTopologyBuffer});
      return input;
    };
    if (split_sinks) {
      root->set_loads({add_buffer("light_buffer", "CAPLOOSEBUF", 7000, {design.findPin("sink/CLK")}),
                       add_buffer("heavy_buffer", "CAPLOOSEBUF", 11000, {design.findPin("heavy/CLK")})});
    } else {
      const auto name = index == 0U ? "buffer" : "other_buffer";
      const auto x = index == 0U ? 5000 : 8000;
      root->set_loads({add_buffer(name, initial_master, x, sinks)});
    }
  }

  auto logContains(std::string_view entry) const -> bool
  {
    std::ifstream stream(CTSDM.getLogPath());
    const std::string log((std::istreambuf_iterator<char>(stream)), {});
    return log.find(entry) != std::string::npos;
  }

 private:
  std::filesystem::path _dir;
};

TEST_F(OptimizationCheckpointTest, PublishesSizingEditsOnlyWhenTrackingIsEnabled)
{
  ASSERT_NO_FATAL_FAILURE(initialize());
  for (const bool track : {false, true}) {
    SCOPED_TRACE(track);
    std::unique_ptr<Design> design;
    ClockLayout layout;
    ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
    const auto summary = track ? OptimizeClockTree(CTSDM, design, layout, true) : OptimizeClockTree(CTSDM, design, layout);
    ASSERT_TRUE(summary.success) << summary.reason;
    EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "CAPLOOSEBUF");
    EXPECT_EQ(summary.accepted_edit_count, 1U);
    EXPECT_EQ(summary.accepted_sizing_edit_count, track ? std::optional<std::size_t>{1U} : std::nullopt);
  }
}

TEST_F(OptimizationCheckpointTest, CommitsAnIndependentClockAfterRejectingAnotherClock)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kSizing, true));
  auto design = CTSDM.cloneDesign();
  ClockLayout layout;
  ASSERT_EQ(design->get_clocks().size(), 2U);
  ASSERT_NO_FATAL_FAILURE(prepareClock(*design, layout, 0U));
  ASSERT_NO_FATAL_FAILURE(prepareClock(*design, layout, 1U));
  ASSERT_TRUE(design->rebuildClockDAG());
  ASSERT_TRUE(ClockLayoutProjection::refreshNetGeometry(layout, *design).ok());
  layout.findClock(0U)->insts.clear();

  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);

  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(summary.optimized_clock_count, 1U);
  EXPECT_EQ(summary.accepted_sizing_edit_count, 1U);
  EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "GOODBUF");
  EXPECT_EQ(design->findInst("other_buffer")->get_cell_master(), "CAPLOOSEBUF");
  EXPECT_TRUE(logContains("rejected physical edit batch: pass=DelayReduction, clock=" + design->get_clocks().at(0U)->get_clock_name()));
  EXPECT_TRUE(logContains("pass=DelayReduction, clock=" + design->get_clocks().at(1U)->get_clock_name() + ", edits=1, accepted=1"));
}

TEST_F(OptimizationCheckpointTest, AdvancesThroughEachCheckpointExactlyOnce)
{
  ASSERT_NO_FATAL_FAILURE(initialize());
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));

  ASSERT_TRUE(OptimizeClockTree(CTSDM, design, layout).success);

  std::ifstream log(CTSDM.getLogPath());
  std::vector<std::string> checkpoints;
  for (std::string line; std::getline(log, line);) {
    if (line.find("Unified optimization total checkpoint=") != std::string::npos) {
      const auto begin = line.find(", pass=") + std::string_view(", pass=").size();
      checkpoints.push_back(line.substr(begin, line.find(',', begin) - begin));
      EXPECT_NE(line.find("DRVs=0/0/0, full_track_violations=0"), std::string::npos);
    }
  }
  EXPECT_EQ(checkpoints, (std::vector<std::string>{"Initial", "ElectricalClosure", "DelayReduction", "PowerAreaRecovery", "SkewBalance", "Polish"}));
}

TEST_F(OptimizationCheckpointTest, DiscardsSizingEditsWhenBatchCannotBeMaterialized)
{
  ASSERT_NO_FATAL_FAILURE(initialize());
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  // Timing can price the design, but materialization cannot update the
  // buffer placement when its layout record is missing.
  layout.findClock(0U)->insts.clear();
  const auto* incumbent = design.get();
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(design.get(), incumbent);
  EXPECT_EQ(summary.accepted_edit_count, 0U);
  EXPECT_EQ(summary.accepted_sizing_edit_count, 0U);
  EXPECT_TRUE(logContains("rejected physical edit batch: pass=DelayReduction"));
}

TEST_F(OptimizationCheckpointTest, RejectedMeasuredBatchDiscardsAllSizingEdits)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kBatchRejected));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto* incumbent = design.get();
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(design.get(), incumbent);
  EXPECT_EQ(summary.accepted_edit_count, 0U);
  EXPECT_EQ(summary.accepted_sizing_edit_count, 0U);
  EXPECT_TRUE(logContains("pass=DelayReduction, clock=clock, edits=1, accepted=0"));
}

TEST_F(OptimizationCheckpointTest, RetainedMaterializedRepairAddsItsSizingEdits)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kRepairRetained));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "CAPLOOSEBUF");
  EXPECT_EQ(summary.accepted_edit_count, 3U);  // Two resizes and one move.
  EXPECT_EQ(summary.accepted_sizing_edit_count, 2U);
  EXPECT_TRUE(logContains("pass=ElectricalClosure, retained=1, clock=clock"));
  EXPECT_EQ(summary.electrical_violations.total(), 0U);
}

TEST_F(OptimizationCheckpointTest, EqualViolationCountStillTriggersMaterializedRepair)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kRepairEqualDrv));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "CAPLOOSEBUF");
  EXPECT_TRUE(logContains("pass=ElectricalClosure, retained=1, clock=clock"));
  EXPECT_EQ(summary.electrical_violations.total(), 0U);
}

TEST_F(OptimizationCheckpointTest, RetainsStrictlyImprovingSlewAtEqualViolationCount)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kRepairPartial));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(summary.status, "optimized_with_residual_drv");
  EXPECT_EQ(summary.electrical_violations.cap, 0U);
  EXPECT_EQ(summary.electrical_violations.slew, 1U);
  EXPECT_EQ(summary.electrical_violations.fanout, 0U);
  EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "CAPLOOSEBUF");
  EXPECT_EQ(summary.accepted_edit_count, 3U);
  EXPECT_EQ(summary.accepted_sizing_edit_count, 2U);
  EXPECT_TRUE(logContains("pass=Initial, retained=1, clock=clock"));
  EXPECT_TRUE(logContains("DRVs=1/1/0"));
  EXPECT_TRUE(logContains("Materialized DRV repair: round=2, before=1, after=1, edits=1, retained=1"));
  EXPECT_TRUE(logContains("pass=ElectricalClosure, retained=1, buffer_count=1, area_um2=2"));
  EXPECT_TRUE(logContains("Error reportResidualViolations] ERROR: Unresolved materialized clock DRV"));
  EXPECT_TRUE(logContains("ERROR: Final materialized clock DRVs"));
  EXPECT_TRUE(logContains("Materialized Clock Electrical Legal | no"));
}

TEST_F(OptimizationCheckpointTest, EqualCountBudgetStillAllowsTheFinalCountDrop)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kPartialThenLegal));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_TRUE(logContains("Materialized DRV repair: round=2, before=1, after=1, edits=1, retained=1"));
  EXPECT_TRUE(logContains("Materialized DRV repair: round=3, before=1, after=0, edits=1, retained=1"));
  EXPECT_EQ(summary.electrical_violations.total(), 0U);
}

TEST_F(OptimizationCheckpointTest, RetainsPartialRepairAndDiscardsNonImprovingRepairRound)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kRepairRejected));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(summary.status, "optimized_with_residual_drv");
  EXPECT_EQ(summary.electrical_violations.cap, 0U);
  EXPECT_EQ(summary.electrical_violations.slew, 1U);
  EXPECT_EQ(summary.electrical_violations.fanout, 0U);
  EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "CAPTIGHTBUF");
  EXPECT_EQ(summary.accepted_edit_count, 2U);
  EXPECT_EQ(summary.accepted_sizing_edit_count, 1U);
  EXPECT_TRUE(logContains("pass=Initial, retained=1, clock=clock"));
  EXPECT_TRUE(logContains("DRVs=1/1/0"));
  EXPECT_TRUE(logContains("Materialized DRV repair: round=2, before=1, after=1, edits=1, retained=0"));
  EXPECT_TRUE(logContains("pass=ElectricalClosure, retained=1, buffer_count=1, area_um2=1.5"));
  EXPECT_TRUE(logContains("Error reportResidualViolations] ERROR: Unresolved materialized clock DRV"));
  EXPECT_TRUE(logContains("ERROR: Final materialized clock DRVs"));
  EXPECT_TRUE(logContains("Materialized Clock Electrical Legal | no"));
}

TEST_F(OptimizationCheckpointTest, CascadedMaterializedSlewRepairReevaluatesEachRound)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kCascadedSlewRepair));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout, false, "CAPTIGHTBUF"));
  auto& wrapper = CTSDM.getWrapper();
  auto& sta = CTSDM.getFastSTA();
  const auto& config = CTSDM.getConfig();
  ClockOptContext facts;
  for (const auto* name : {"CAPTIGHTBUF", "CAPLOOSEBUF", "CAPFINALBUF"}) {
    auto model = FastStaLiberty::extractBufferCell(wrapper, name);
    ASSERT_TRUE(model) << name;
    const auto geometry = wrapper.queryClockBufferGeometry(name, model->input_port, model->output_port);
    ASSERT_TRUE(geometry) << name;
    facts.masters.push_back({std::move(*model), *geometry, wrapper.queryPinRoutingLayers(name, "A"), wrapper.queryPinRoutingLayers(name, "Y")});
  }
  ClockPlacementCache placement_cache;
  facts.electrical_limits = ScopedElectricalLimits(CTSDM.getTimingConstraints());
  const auto& layers = config.get_routing_layers();
  const auto technology = wrapper.queryClockWireTechnology(static_cast<int>(layers.front()), layers);
  ASSERT_TRUE(technology);
  facts.routing
      = std::make_unique<RouteEstimator>(wrapper.queryConfiguredClockRouteSegmentRcAffine(config, &*technology), wrapper.queryClockRouteObstructions(layers),
                                         wrapper.queryClockPinAccessObstructions(*technology, std::nullopt), wrapper.queryClockWireOccupancy(*technology),
                                         std::make_shared<const ClockWireTechnology>(*technology));
  const auto placement = placement_cache.prepared(wrapper);
  ASSERT_TRUE(placement);
  const auto* clock = design->get_clocks().front();
  const auto slew_limit = config.get_max_buf_tran();
  facts.environment = {.routing = facts.routing.get(),
                       .placement = placement,
                       .masters = facts.masters,
                       .cap_limit_pf = config.get_max_cap(),
                       .slew_limit_ns = slew_limit,
                       .fanout_limit = config.get_max_fanout(),
                       .target_ns = config.get_skew_bound(),
                       .electrical_limits = &facts.electrical_limits,
                       .wrapper = &wrapper,
                       .clock_name = clock->get_clock_name()};
  ScopedFastStaContext context;
  for (const std::size_t expected_slew_count : {2U, 1U, 0U}) {
    SCOPED_TRACE(expected_slew_count);
    const auto proposal = CTSDM.buildClockProposalContext(*design, layout, 0U, context.id(), false);
    ASSERT_TRUE(proposal.context_id) << proposal.failure_reason;
    context = ScopedFastStaContext(&sta, *proposal.context_id);
    const auto state = EvaluateClockState(*design, *clock, wrapper, facts, sta, *context.id(), slew_limit, {slew_limit, slew_limit});
    ASSERT_TRUE(state);
    ASSERT_EQ(state->violations.slew, expected_slew_count);
    ASSERT_EQ(state->violations.total(), expected_slew_count);
    if (expected_slew_count == 0U) {
      break;
    }
    ClockTreeModel tree(facts.environment, state->branches);
    RepairClockDrv(tree, state->violations.violating_nodes);
    ASSERT_EQ(tree.edits(), 1U);
    ASSERT_TRUE(ApplyClockTreeEdits(*design, layout, 0U, 4U, tree, facts.balancing_cells));
    ASSERT_TRUE(design->rebuildClockDAG());
    ASSERT_TRUE(ClockLayoutProjection::refreshNetGeometry(layout, *design).ok());
  }
  EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "CAPFINALBUF");
}

TEST_F(OptimizationCheckpointTest, RepeatedRepairCheckpointNamesAvoidExistingInstancesAndNets)
{
  ASSERT_NO_FATAL_FAILURE(initialize());
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto* clock = design->get_clocks().front();
  const auto* root = clock->get_clock_source_net();
  const auto* buffer_input = root->get_loads().front();
  TreeFixture fixture;
  fixture.environment.wrapper = &CTSDM.getWrapper();
  const auto stage = fixture.stage(0U, 5100);
  const auto first = fixture.endpoint(stage, 10100);
  const auto second = fixture.endpoint(stage, 14100, 0.1);
  fixture.nodes[0].input_pin = Design::getPinFullName(root->get_driver());
  fixture.nodes[stage].input_pin = Design::getPinFullName(buffer_input);
  fixture.nodes[stage].editDriver().net = "buffer_leaf";
  fixture.nodes[stage].editDriver().instance = "buffer";
  fixture.nodes[stage].editDriver().output = {5900, 500};
  fixture.nodes[stage].editDriver().placement.reset();
  fixture.nodes[stage].editDriver().cell = &fixture.masters[0].liberty;
  fixture.masters[0].liberty.cell_master = "GOODBUF";
  for (const auto id : {first, second}) {
    fixture.nodes[id].input_pin = id == first ? "sink/CLK" : "heavy/CLK";
  }
  fixture.nodes[stage].editDriver().cap_limit_pf = 0.09;
  fixture.nodes[stage].editDriver().driver_cap_limit_pf = 0.09;
  const auto next = fixture.nodes.size();
  const unsigned checkpoint = 4U;
  const auto base = "cts_unified_opt_0_4_" + std::to_string(next);
  const auto* occupied_instance = design->makeInst(base + "_buf");
  const auto* occupied_net = design->makeNet(base + "_1_net");
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  ASSERT_TRUE(tree.insert(stage, std::array{second}, {7003, 101}, Objective::kMaterializedMargin, std::numeric_limits<double>::infinity()));
  std::unordered_set<std::string> balancing;
  ASSERT_TRUE(ApplyClockTreeEdits(*design, layout, 0U, checkpoint, tree, balancing));
  EXPECT_EQ(design->findInst(base + "_buf"), occupied_instance);
  EXPECT_EQ(design->findNet(base + "_1_net"), occupied_net);
  const auto* inserted = design->findInst(base + "_2_buf");
  const auto* inserted_net = design->findNet(base + "_2_net");
  ASSERT_NE(inserted, nullptr);
  ASSERT_NE(inserted_net, nullptr);
  EXPECT_EQ(inserted_net->get_driver()->get_inst(), inserted);
  EXPECT_EQ(design->findPin("heavy/CLK")->get_net(), inserted_net);
  EXPECT_TRUE(design->rebuildClockDAG());
}

TEST_F(OptimizationCheckpointTest, OnlyProposesTheElectricallyLegalDownsize)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kRefinement));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout, true));
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(design->findInst("light_buffer")->get_cell_master(), "GOODBUF");
  EXPECT_EQ(design->findInst("heavy_buffer")->get_cell_master(), "CAPLOOSEBUF");
  EXPECT_EQ(summary.accepted_edit_count, 1U);
  EXPECT_FALSE(logContains("pass=Polish, clock=clock, edits=2, accepted=1"));
  EXPECT_EQ(summary.accepted_sizing_edit_count, 1U);
  EXPECT_TRUE(logContains("pass=PowerAreaRecovery, clock=clock, edits=1, accepted=1"));
  EXPECT_FALSE(logContains("excluded_culprits="));
}

TEST(UnifiedOpt, MaterializedMiddleArcSlewTriggersElectricalRepair)
{
  const auto test_dir = std::filesystem::path(__FILE__).parent_path();
  const std::vector<std::string> libraries{
      (test_dir / "UnifiedOptRepair.lib").string(),
      (test_dir.parent_path().parent_path() / "data_manager/adapter/fast_sta/FastSTAContracts.lib").string(),
  };
  dmInst->get_config().set_lib_paths(libraries);
  ASSERT_TRUE(dmInst->readLib(libraries));
  constexpr int dbu_per_um = 100;
  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(dbu_per_um);
  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  ClockOptContext facts{};
  facts.masters = {makeMaster("REPAIR_MULTI_ARC_BUF", 1.0, 0.03), makeMaster("REPAIR_STRONG_BUF", 2.0, 0.04)};
  facts.masters[1].geometry.width_dbu = 8;
  for (auto& master : facts.masters) {
    auto* physical = layout.get_cell_master_list()->set_cell_master(master.liberty.cell_master);
    physical->set_width(static_cast<uint32_t>(master.geometry.width_dbu));
    physical->set_height(static_cast<uint32_t>(master.geometry.height_dbu));
    auto liberty = FastStaLiberty::extractCellArc(wrapper, master.liberty.cell_master, "A", "Y");
    if (!liberty) {
      FAIL() << "Missing Liberty arc for " << master.liberty.cell_master;
    }
    master.liberty = std::move(*liberty);
  }

  Pin source("clk", PinType::kIn, {3, 101}, nullptr, nullptr, true);
  Inst multi("multi", facts.masters[0].liberty.cell_master, InstType::kBuffer, {100, 100});
  multi.set_orientation(CellOrientation::kN);
  multi.set_placement_status(PlacementStatus::kPlaced);
  Pin multi_a("A", PinType::kIn, {101, 101}, &multi);
  Pin multi_y("Y", PinType::kOut, {103, 101}, &multi);
  multi.add_pin(&multi_a);
  multi.add_pin(&multi_y);
  Inst next("next", facts.masters[1].liberty.cell_master, InstType::kBuffer, {200, 100});
  Pin next_a("A", PinType::kIn, {201, 101}, &next);
  Pin next_y("Y", PinType::kOut, {203, 101}, &next);
  next.add_pin(&next_a);
  next.add_pin(&next_y);
  Inst near_ff("near_ff", "SEQ", InstType::kFlipFlop, {201, 101});
  Inst far_ff("far_ff", "SEQ", InstType::kFlipFlop, {303, 101});
  Pin near_sink("CLK", PinType::kIn, {201, 101}, &near_ff);
  Pin far_sink("CLK", PinType::kIn, {303, 101}, &far_ff);
  near_ff.add_pin(&near_sink);
  far_ff.add_pin(&far_sink);

  Design design;
  auto* clock = design.makeClock("clock", "root");
  clock->set_clock_period_ns(1.0);
  clock->set_clock_source(&source);
  clock->add_load(&near_sink);
  clock->add_load(&far_sink);
  FastStaClockRouteGeometry route{.design_dbu_per_um = dbu_per_um, .clock_nets = {}};
  const auto add_net = [&](const std::string& name, Pin& driver, const std::vector<Pin*>& loads) -> Net* {
    auto* net = design.makeNet(name);
    net->set_driver(&driver);
    net->set_loads(loads);
    driver.set_net(net);
    for (auto* load : loads) {
      load->set_net(net);
    }
    clock->add_net(net);
    const auto from = driver.get_location();
    const auto to = loads.front()->get_location();
    route.clock_nets.push_back({.net_name = name,
                                .routed_segments = {{.begin = {from.get_x(), from.get_y()},
                                                     .end = {to.get_x(), to.get_y()},
                                                     .resistance_ohm = 0.1,
                                                     .capacitance_pf = 0.001,
                                                     .electrical_values_valid = true}}});
    return net;
  };
  clock->set_clock_source_net(add_net("root", source, {&multi_a}));
  add_net("middle", multi_y, {&next_a, &near_sink});
  add_net("leaf", next_y, {&far_sink});
  ASSERT_TRUE(clock->addPropagationArc({.inst = &multi, .input_pin = &multi_a, .output_pin = &multi_y, .origin = ClockPropagationOrigin::kSynthesized}).ok());
  ASSERT_TRUE(clock->addPropagationArc({.inst = &next, .input_pin = &next_a, .output_pin = &next_y, .origin = ClockPropagationOrigin::kTracedInput}).ok());

  constexpr double slew_limit_ns = 0.12;
  FastSTA sta;
  sta.bindEnvironment({.wrapper = &wrapper,
                       .dbu_per_um = dbu_per_um,
                       .routing_layer = 1,
                       .root_input_slew_ns = 0.02,
                       .max_cap_pf = 0.5,
                       .max_fanout_count = 8U,
                       .max_buf_tran_ns = slew_limit_ns,
                       .max_sink_tran_ns = slew_limit_ns});
  const auto built = sta.buildContext({.clock = clock, .route_geometry = &route, .require_power = false});
  if (!built.context_id) {
    FAIL() << built.failure_reason;
  }
  const auto context_id = *built.context_id;

  facts.routing = std::make_unique<icts::RouteEstimator>(ClockRouteSegmentRc{.dbu_per_um = dbu_per_um}, ClockRouteObstructions{});
  facts.environment = {.routing = facts.routing.get(),
                       .placement = LocalLegalization::prepareCellEnvironment(placement()),
                       .masters = facts.masters,
                       .cap_limit_pf = 0.5,
                       .slew_limit_ns = slew_limit_ns,
                       .fanout_limit = 8U};
  const auto eval_state = EvaluateClockState(design, *clock, wrapper, facts, sta, context_id, slew_limit_ns, {slew_limit_ns, slew_limit_ns});
  if (!eval_state) {
    FAIL() << "Missing materialized clock snapshot";
  }
  const auto& measured = *eval_state;
  EXPECT_EQ(measured.violations.total(), 1U);
  EXPECT_EQ(measured.violations.slew, 1U);
  const auto driver = std::ranges::find(measured.branches, std::string{"middle"}, &Branch::netName);
  ASSERT_NE(driver, measured.branches.end());
  const TimingValues worst{0.09, 0.04, 0.09, 0.04};
  for (std::size_t state = 0; state < worst.size(); ++state) {
    EXPECT_NEAR(driver->driverData().output_slew.values[state], worst[state], kTolerance);
  }
  const auto stage = static_cast<NodeId>(driver - measured.branches.begin());
  EXPECT_EQ(measured.violations.violating_nodes, (std::vector{stage}));
  for (const auto* pin : {&next_a, &near_sink}) {
    const auto load = std::ranges::find(measured.branches, Design::getPinFullName(pin), &Branch::inputPinName);
    ASSERT_NE(load, measured.branches.end());
    EXPECT_NEAR(load->signal.arrival[0], 0.03, 0.001);
    EXPECT_NEAR(load->signal.arrival[2], 0.08, 0.001);
    EXPECT_NEAR(load->signal.slew[0], 0.02, 0.001);
    EXPECT_NEAR(load->signal.slew[2], 0.03, 0.001);
    for (std::size_t state = 0; state < worst.size(); ++state) {
      EXPECT_NEAR(load->signal.electricalSlew().values[state], worst[state], 0.001);
    }
  }
  ClockTreeModel tree(facts.environment, measured.branches);
  tree.trackSizingEdits();
  EXPECT_NEAR(tree.utilization(stage, false), 1.5, kTolerance);
  RepairClockDrv(tree);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 1U);
  EXPECT_EQ(tree.nodes()[stage].driverData().cell, &facts.masters[1].liberty);
  EXPECT_LE(tree.utilization(stage, false), 1.0);
}

TEST(UnifiedOpt, MaterializedMixedPolarityMuxSlewTriggersElectricalRepair)
{
  const auto test_dir = std::filesystem::path(__FILE__).parent_path();
  const std::vector<std::string> libraries{
      (test_dir / "UnifiedOptRepair.lib").string(),
      (test_dir.parent_path().parent_path() / "data_manager/adapter/fast_sta/FastSTAContracts.lib").string(),
  };
  dmInst->get_config().set_lib_paths(libraries);
  ASSERT_TRUE(dmInst->readLib(libraries));

  constexpr int dbu_per_um = 100;
  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(dbu_per_um);
  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  ClockOptContext facts{};
  facts.masters = {makeMaster("GOODBUF", 1.0, 0.10), makeMaster("REPAIR_STRONG_BUF", 2.0, 0.04)};
  facts.masters[1].geometry.width_dbu = 8;
  for (const auto* name : {"GOODBUF", "REPAIR_STRONG_BUF", "REPAIR_MIXED_INV", "REPAIR_MIXED_MUX", "SEQ"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(std::string_view{name} == "REPAIR_STRONG_BUF" ? 8 : 4);
    master->set_height(4);
  }
  for (auto& master : facts.masters) {
    const auto liberty = FastStaLiberty::extractCellArc(wrapper, master.liberty.cell_master, "A", "Y");
    if (!liberty) {
      FAIL() << "Missing Liberty arc for " << master.liberty.cell_master;
    }
    master.liberty = *liberty;
  }

  Pin source("clk", PinType::kIn, {3, 101}, nullptr, nullptr, true);
  Inst inv("inv", "REPAIR_MIXED_INV", InstType::kInverter, {52, 100});
  Pin inv_a("A", PinType::kIn, {53, 101}, &inv);
  Pin inv_y("Y", PinType::kOut, {55, 101}, &inv);
  inv.set_pins({&inv_a, &inv_y});
  Inst mux("mux", "REPAIR_MIXED_MUX", InstType::kMux, {100, 100});
  Pin mux_a("A", PinType::kIn, {101, 101}, &mux);
  Pin mux_b("B", PinType::kIn, {101, 101}, &mux);
  Pin mux_s("S", PinType::kIn, {102, 101}, &mux);
  Pin mux_y("Y", PinType::kOut, {103, 101}, &mux);
  mux.set_pins({&mux_a, &mux_b, &mux_s, &mux_y});
  Inst fixed("fixed", "REPAIR_MIXED_INV", InstType::kInverter, {152, 100});
  Pin fixed_a("A", PinType::kIn, {153, 101}, &fixed);
  Pin fixed_y("Y", PinType::kOut, {155, 101}, &fixed);
  fixed.set_pins({&fixed_a, &fixed_y});
  Inst weak("weak", "GOODBUF", InstType::kBuffer, {200, 100});
  weak.set_orientation(CellOrientation::kN);
  weak.set_placement_status(PlacementStatus::kPlaced);
  Pin weak_a("A", PinType::kIn, {201, 101}, &weak);
  Pin weak_y("Y", PinType::kOut, {203, 101}, &weak);
  weak.set_pins({&weak_a, &weak_y});
  Inst ff("ff", "SEQ", InstType::kFlipFlop, {303, 101});
  Pin sink("CLK", PinType::kClock, {303, 101}, &ff);
  ff.add_pin(&sink);

  Design design;
  auto* clock = design.makeClock("clock", "root");
  clock->set_clock_period_ns(1.0);
  clock->set_clock_source(&source);
  clock->add_load(&sink);
  FastStaClockRouteGeometry route{.design_dbu_per_um = dbu_per_um, .clock_nets = {}};
  const auto connect = [&](const std::string& name, Pin& driver, const std::vector<Pin*>& loads) -> Net* {
    auto* net = design.makeNet(name);
    net->set_driver(&driver);
    net->set_loads(loads);
    driver.set_net(net);
    clock->add_net(net);
    route.clock_nets.push_back({.net_name = name, .routed_segments = {}});
    auto from = driver.get_location();
    for (auto* load : loads) {
      load->set_net(net);
      const auto to = load->get_location();
      route.clock_nets.back().routed_segments.push_back({.begin = {from.get_x(), from.get_y()},
                                                         .end = {to.get_x(), to.get_y()},
                                                         .resistance_ohm = 0.1,
                                                         .capacitance_pf = 0.001,
                                                         .electrical_values_valid = true});
      from = to;
    }
    return net;
  };
  clock->set_clock_source_net(connect("root", source, {&inv_a, &mux_a}));
  connect("inverted", inv_y, {&mux_b});
  connect("selected", mux_y, {&fixed_a});
  connect("editable_input", fixed_y, {&weak_a});
  connect("leaf", weak_y, {&sink});
  ASSERT_TRUE(clock
                  ->addPropagationArc({.inst = &inv,
                                       .input_pin = &inv_a,
                                       .output_pin = &inv_y,
                                       .kind = ClockPropagationKind::kInverter,
                                       .origin = ClockPropagationOrigin::kTracedInput})
                  .ok());
  ASSERT_TRUE(clock
                  ->addPropagationArc({.inst = &mux,
                                       .input_pin = &mux_a,
                                       .output_pin = &mux_y,
                                       .kind = ClockPropagationKind::kClockMux,
                                       .origin = ClockPropagationOrigin::kTracedInput})
                  .ok());
  ASSERT_TRUE(clock
                  ->addPropagationArc({.inst = &fixed,
                                       .input_pin = &fixed_a,
                                       .output_pin = &fixed_y,
                                       .kind = ClockPropagationKind::kInverter,
                                       .origin = ClockPropagationOrigin::kTracedInput})
                  .ok());
  ASSERT_TRUE(clock->addPropagationArc({.inst = &weak, .input_pin = &weak_a, .output_pin = &weak_y}).ok());

  WrapperTimingGraph graph;
  graph.status = WrapperTimingGraphStatus::kComplete;
  for (const auto* pin : {&source, &inv_a, &inv_y, &mux_a, &mux_b, &mux_s, &mux_y, &fixed_a, &fixed_y, &weak_a, &weak_y, &sink}) {
    const auto* inst = pin->get_inst();
    const bool output = pin == &inv_y || pin == &mux_y || pin == &fixed_y || pin == &weak_y;
    const auto cap = !output && inst != nullptr ? wrapper.queryPinCapacitance(pin).value_or(0.0) : 0.0;
    std::string function;
    if (pin == &mux_y) {
      function = "(A & !S) | (B & S)";
    } else if (output) {
      function = pin == &weak_y ? "A" : "!A";
    }
    graph.nodes.push_back({.pin_name = Design::getPinFullName(pin),
                           .inst_name = inst == nullptr ? "" : inst->get_name(),
                           .cell_master = inst == nullptr ? "" : inst->get_cell_master(),
                           .x_dbu = pin->get_location().get_x(),
                           .y_dbu = pin->get_location().get_y(),
                           .input_cap_pf = cap,
                           .input_cap_pf_by_timing = {{{cap, cap}, {cap, cap}}},
                           .max_slew_ns = inst == nullptr ? 0.0 : wrapper.queryLibertyPinSlewLimit(pin).value_or(0.0),
                           .input = !output,
                           .output = output,
                           .top_level = pin == &source,
                           .port_name = pin->get_name(),
                           .logic_function = function,
                           .clock_pin = pin == &sink,
                           .input_cap_profile_available = !output && inst != nullptr});
  }
  const auto add_arc = [&](const Pin& input, const Pin& output, bool inverted) -> void {
    graph.arcs.push_back({.inst_name = input.get_inst()->get_name(),
                          .cell_master = input.get_inst()->get_cell_master(),
                          .input_port = input.get_name(),
                          .output_port = output.get_name(),
                          .input_pin = Design::getPinFullName(&input),
                          .output_pin = Design::getPinFullName(&output),
                          .positive_unate = !inverted,
                          .negative_unate = inverted});
  };
  add_arc(inv_a, inv_y, true);
  add_arc(mux_a, mux_y, false);
  add_arc(mux_b, mux_y, false);
  add_arc(fixed_a, fixed_y, true);
  add_arc(weak_a, weak_y, false);

  constexpr double loose_limit = 0.2;
  constexpr double fall_limit = 0.06;
  SdcClockData constraints;
  constraints.electrical_limits = {
      {.rule = SdcElectricalRule::kTransition,
       .scope = SdcElectricalScope::kPin,
       .object_name = "weak/Y",
       .value = fall_limit,
       .transition = SdcTransition::kFall},
      {.rule = SdcElectricalRule::kTransition,
       .scope = SdcElectricalScope::kPin,
       .object_name = "ff/CLK",
       .value = fall_limit,
       .transition = SdcTransition::kFall},
  };
  FastSTA sta;
  sta.bindEnvironment({.wrapper = &wrapper,
                       .dbu_per_um = dbu_per_um,
                       .routing_layer = 1,
                       .root_input_slew_ns = 0.02,
                       .max_cap_pf = 0.5,
                       .max_fanout_count = 8U,
                       .max_buf_tran_ns = loose_limit,
                       .max_sink_tran_ns = loose_limit});
  const auto built = sta.buildContext(
      {.clock = clock, .route_geometry = &route, .timing_graph = &graph, .constraints = &constraints, .require_power = false, .propagate_all_clocks = true});
  if (!built.context_id) {
    FAIL() << built.failure_reason;
  }
  const auto context_id = *built.context_id;

  facts.routing = std::make_unique<icts::RouteEstimator>(ClockRouteSegmentRc{.dbu_per_um = dbu_per_um}, ClockRouteObstructions{});
  facts.electrical_limits = ScopedElectricalLimits(constraints);
  facts.environment = {.routing = facts.routing.get(),
                       .placement = LocalLegalization::prepareCellEnvironment(placement()),
                       .masters = facts.masters,
                       .cap_limit_pf = 0.5,
                       .slew_limit_ns = loose_limit,
                       .fanout_limit = 8U,
                       .electrical_limits = &facts.electrical_limits,
                       .wrapper = &wrapper,
                       .clock_name = clock->get_clock_name()};
  const auto eval_state = EvaluateClockState(design, *clock, wrapper, facts, sta, context_id, 0.0, {loose_limit, loose_limit});
  if (!eval_state) {
    FAIL() << "Missing materialized clock snapshot";
  }
  const auto& measured = *eval_state;
  EXPECT_EQ(measured.violations.slew, 2U);
  const auto driver = std::ranges::find(measured.branches, std::string{"leaf"}, &Branch::netName);
  ASSERT_NE(driver, measured.branches.end());
  const auto stage = static_cast<NodeId>(driver - measured.branches.begin());
  ASSERT_EQ(driver->driverData().children.size(), 1U);
  const auto terminal = driver->driverData().children.front();
  EXPECT_DOUBLE_EQ(driver->outputLimitNs(false), loose_limit);
  EXPECT_DOUBLE_EQ(driver->outputLimitNs(true), fall_limit);
  EXPECT_EQ(driver->driverData().output_slew.valid, 15U);
  EXPECT_NEAR(driver->driverData().output_slew.values[2], 0.04, kTolerance);
  EXPECT_NEAR(driver->driverData().output_slew.values[3], 0.08, kTolerance);
  EXPECT_EQ(measured.branches[terminal].signal.falling, (std::array<bool, 4>{false, false, false, false}));
  ASSERT_EQ(driver->signal.valid, 15U);
  EXPECT_EQ(driver->signal.falling, (std::array<bool, 4>{false, false, false, false}));
  EXPECT_NEAR(driver->signal.slew[2], 0.05, 0.001);
  EXPECT_NEAR(driver->signal.slew[3], 0.03, 0.001);
  EXPECT_NEAR(driver->signal.electricalSlew().values[3], 0.04, 0.001);

  ClockTreeModel tree(facts.environment, measured.branches);
  tree.trackSizingEdits();
  EXPECT_NEAR(tree.utilization(stage, false), 0.08 / fall_limit, 0.001);
  RepairClockDrv(tree);
  ASSERT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 1U);
  EXPECT_EQ(tree.nodes()[stage].driverData().cell, &facts.masters[1].liberty);
  EXPECT_LE(tree.utilization(stage, false), 1.0);
  EXPECT_NEAR(tree.nodes()[stage].driverData().output_slew.values[3], 0.04, kTolerance);
  EXPECT_NEAR(tree.nodes()[terminal].signal.electricalSlew().values[3], 0.04, 0.001);
  for (std::size_t state = 0; state < driver->signal.slew.size(); ++state) {
    EXPECT_NEAR(tree.nodes()[stage].signal.slew[state], driver->signal.slew[state], kTolerance);
    EXPECT_NEAR(tree.nodes()[stage].signal.arrival[state], driver->signal.arrival[state], kTolerance);
  }

  const auto mixed = std::ranges::find(measured.branches, std::string{"selected"}, &Branch::netName);
  ASSERT_NE(mixed, measured.branches.end());
  EXPECT_FALSE(mixed->edit_net);

  // With S fixed low, only A drives the preserved cell. Its two active A-to-Y arcs
  // must be available for repairing the output load after placement.
  constraints.case_analyses = {{.value = icts::SdcCaseValue::kZero, .objects = {{icts::SdcObjectKind::kPin, "mux/S"}}}};
  const auto selected = sta.buildContext(
      {.clock = clock, .route_geometry = &route, .timing_graph = &graph, .constraints = &constraints, .require_power = false, .propagate_all_clocks = true});
  if (!selected.context_id) {
    FAIL() << selected.failure_reason;
  }
  const auto single = EvaluateClockState(design, *clock, wrapper, facts, sta, *selected.context_id, 0.0, {loose_limit, loose_limit});
  ASSERT_TRUE(single);
  const auto preserved = std::ranges::find(single->branches, std::string{"selected"}, &Branch::netName);
  ASSERT_NE(preserved, single->branches.end());
  ASSERT_NE(preserved->driverData().cell, nullptr);
  EXPECT_EQ(preserved->driverData().cell->timing_arcs.size(), 2U);
  EXPECT_FALSE(preserved->edit_net);
  EXPECT_FALSE(preserved->resize);

  constraints.electrical_limits.push_back(
      {.rule = SdcElectricalRule::kTransition, .scope = SdcElectricalScope::kPin, .object_name = "mux/Y", .value = 0.035, .transition = SdcTransition::kRise});
  const auto repair = sta.buildContext(
      {.clock = clock, .route_geometry = &route, .timing_graph = &graph, .constraints = &constraints, .require_power = false, .propagate_all_clocks = true});
  if (!repair.context_id) {
    FAIL() << repair.failure_reason;
  }
  const auto over = EvaluateClockState(design, *clock, wrapper, facts, sta, *repair.context_id, 0.0, {loose_limit, loose_limit});
  ASSERT_TRUE(over);
  const auto gate = std::ranges::find(over->branches, std::string{"selected"}, &Branch::netName);
  ASSERT_NE(gate, over->branches.end());
  EXPECT_TRUE(gate->edit_net);
  EXPECT_FALSE(gate->resize);
}

TEST(UnifiedOpt, RepricesEarlyAndLateArcWaveformsWithTheLeafReceiverConvention)
{
  TreeFixture fixture(50.0);
  auto& candidate = fixture.masters[1];
  auto fast = candidate.liberty.timing_arc;
  auto slow = fast;
  for (auto& table : fast.delay_tables) {
    std::ranges::fill(table.values, 0.03);
  }
  for (auto& table : fast.slew_tables) {
    std::ranges::fill(table.values, 0.09);
  }
  for (auto& table : slow.delay_tables) {
    std::ranges::fill(table.values, 0.08);
  }
  for (auto& table : slow.slew_tables) {
    std::ranges::fill(table.values, 0.02);
  }
  candidate.liberty.timing_arc = slow;
  candidate.liberty.timing_arcs = {slow, fast};
  candidate.liberty.slew_lower_threshold_rise = candidate.liberty.slew_lower_threshold_fall = 0.2;
  candidate.liberty.slew_upper_threshold_rise = candidate.liberty.slew_upper_threshold_fall = 0.8;
  FastStaLibertyCell receiver;
  receiver.slew_lower_threshold_rise = receiver.slew_lower_threshold_fall = 0.3;
  receiver.slew_upper_threshold_rise = receiver.slew_upper_threshold_fall = 0.7;

  const auto driver = fixture.stage(0U, 23);
  const auto endpoint = fixture.endpoint(driver, 123);
  fixture.nodes[endpoint].editInput().receiver_cell = &receiver;
  const icts::ClockLoad load{.access_geom = {.point = fixture.nodes[endpoint].input}, .pin_cap_pf = fixture.nodes[endpoint].inputData().pin_cap_pf};
  const auto route = fixture.routing.measure(fixture.nodes[driver].driverData().output, std::span(&load, 1U));
  ASSERT_TRUE(route);
  const auto original = FastStaDmpCeff::calcInputPortDelaySlew(0.05, route->elmore_ns[0], FastStaTransition::kRise, &receiver);
  fixture.nodes[endpoint].signal.arrival.fill(0.10 + original.wire_delay_ns);
  fixture.nodes[endpoint].signal.slew.fill(original.load_slew_ns);
  fixture.nodes[endpoint].editInput().input_limit_ns = 0.07;
  ClockTreeModel rejected(fixture.environment, fixture.nodes);
  EXPECT_FALSE(rejected.resize(driver, candidate, Objective::kCriticalDelay));

  fixture.nodes[endpoint].editInput().input_limit_ns = 0.15;
  ClockTreeModel legal(fixture.environment, fixture.nodes);
  ASSERT_TRUE(legal.resize(driver, candidate, Objective::kCriticalDelay));
  const auto early = FastStaDmpCeff::calcInputPortDelaySlew(0.09, route->elmore_ns[0], FastStaTransition::kRise, &receiver);
  const auto late = FastStaDmpCeff::calcInputPortDelaySlew(0.02, route->elmore_ns[0], FastStaTransition::kRise, &receiver);
  const auto& signal = legal.nodes()[endpoint].signal;
  EXPECT_FALSE(legal.nodes()[endpoint].driver());
  EXPECT_NEAR(signal.arrival[0], 0.03 + early.wire_delay_ns, kTolerance);
  EXPECT_NEAR(signal.arrival[2], 0.08 + late.wire_delay_ns, kTolerance);
  EXPECT_NEAR(signal.slew[2], late.load_slew_ns, kTolerance);
  EXPECT_NEAR(signal.electricalSlew().values[2], early.load_slew_ns, kTolerance);
}

TEST(UnifiedOpt, ScopedLibPinLimitsRejectResizeAndInsertion)
{
  Wrapper wrapper;
  for (const auto rule : {SdcElectricalRule::kTransition, SdcElectricalRule::kCapacitance}) {
    const double limit = rule == SdcElectricalRule::kTransition ? 0.03 : 0.005;
    SdcClockData constraints;
    constraints.electrical_limits = {{.rule = rule, .scope = SdcElectricalScope::kLibPin, .object_name = "strong/Y", .value = limit},
                                     {.rule = rule, .scope = SdcElectricalScope::kLibPin, .object_name = "weak/Y", .value = limit}};
    const ScopedElectricalLimits scoped(constraints);
    TreeFixture resize_fixture;
    resize_fixture.environment.slew_limit_ns = 0.10;
    const auto stage = resize_fixture.stage(0U, 23);
    resize_fixture.endpoint(stage, 23);
    ClockTreeModel baseline(resize_fixture.environment, resize_fixture.nodes);
    ASSERT_TRUE(baseline.resize(stage, resize_fixture.masters[1], Objective::kCriticalDelay));
    resize_fixture.environment.electrical_limits = &scoped;
    resize_fixture.environment.wrapper = &wrapper;
    ClockTreeModel constrained(resize_fixture.environment, resize_fixture.nodes);
    EXPECT_FALSE(constrained.resize(stage, resize_fixture.masters[1], Objective::kCriticalDelay));

    TreeFixture insert_fixture;
    insert_fixture.environment.slew_limit_ns = 0.10;
    insert_fixture.environment.robust_slew_limit_ns = 0.10;
    const auto early = insert_fixture.stage(0U, 3, 1U);
    insert_fixture.endpoint(early);
    const auto late = insert_fixture.stage(0U, 3, 3U);
    insert_fixture.endpoint(late, 3, 0.01, 0.2);
    ClockTreeModel baseline_insert(insert_fixture.environment, insert_fixture.nodes);
    ASSERT_TRUE(baseline_insert.insert(0U, std::span(&early, 1U), {3, 101}, Objective::kPadding, baseline_insert.area() + 2.0));
    insert_fixture.environment.electrical_limits = &scoped;
    insert_fixture.environment.wrapper = &wrapper;
    ClockTreeModel constrained_insert(insert_fixture.environment, insert_fixture.nodes);
    EXPECT_FALSE(constrained_insert.insert(0U, std::span(&early, 1U), {3, 101}, Objective::kPadding, constrained_insert.area() + 2.0));
  }
}

TEST(UnifiedOpt, RecoveryPreservesTheDirectedSkewOfTimedForks)
{
  TreeFixture fixture;
  const auto resized = fixture.stage(0U, 23, 1U);
  const auto launch = fixture.endpoint(resized, 23, 0.01, 0.085);
  const auto capture = fixture.endpoint(fixture.stage(0U, 43), 43);
  fixture.endpoint(fixture.stage(0U, 83), 83, 0.01, 0.30);
  const ClockPathBudget setup{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.10, .timing = {}};
  const ClockPathBudget hold{.late = capture, .early = launch, .slack_at_zero_skew_ns = 0.0, .timing = {}};

  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto initial = tree.window();
  tree.protectClockPaths(std::span(&setup, 1U), fixture.environment.target_ns);
  EXPECT_FALSE(tree.resize(resized, fixture.masters.front(), Objective::kDownsize));
  EXPECT_EQ(tree.window().max, initial.max);
  EXPECT_EQ(tree.nodes()[resized].driverData().cell, &fixture.masters[1].liberty);
  tree.protectClockPaths(std::span(&hold, 1U), fixture.environment.target_ns);
  EXPECT_TRUE(tree.resize(resized, fixture.masters.front(), Objective::kDownsize));
  EXPECT_EQ(tree.window().max, initial.max);
}

TEST(UnifiedOpt, RechecksEachAffectedPathWhenTheWorstPairAtAForkChanges)
{
  TreeFixture fixture;
  const auto left = fixture.stage(0U, 23, 1U);
  const auto resized = fixture.stage(left, 43, 1U);
  const auto rising = fixture.endpoint(resized, 43, 0.01, 0.085);
  const auto peer = fixture.endpoint(fixture.stage(left, 63, 1U), 63, 0.01, 0.095);
  const auto right = fixture.stage(0U, 83, 1U);
  const auto capture = fixture.endpoint(fixture.stage(right, 103), 103);
  fixture.endpoint(fixture.stage(0U, 123), 123, 0.01, 0.30);
  const ClockPathBudget worst{.late = peer, .early = capture, .slack_at_zero_skew_ns = 0.05, .timing = {.skew_ns = 0.055, .slack_ns = -0.005}};
  const ClockPathBudget other{.late = rising, .early = capture, .slack_at_zero_skew_ns = 0.15, .timing = {.skew_ns = 0.045, .slack_ns = 0.105}};

  ClockTreeModel one_path(fixture.environment, fixture.nodes);
  one_path.protectClockPaths(std::span(&worst, 1U), fixture.environment.target_ns);
  ASSERT_TRUE(one_path.resize(resized, fixture.masters.front(), Objective::kDownsize));
  const std::array paths{worst, other};
  ClockTreeModel both(fixture.environment, fixture.nodes);
  both.protectClockPaths(paths, fixture.environment.target_ns);
  EXPECT_FALSE(both.resize(resized, fixture.masters.front(), Objective::kDownsize));
  EXPECT_EQ(both.nodes()[resized].driverData().cell, &fixture.masters[1].liberty);
}

TEST(UnifiedOpt, SharedBoundaryMeasuresGlobalWnsByCheckKind)
{
  std::array<ClockEvalState, 2> clocks;
  auto& clock = clocks.front();
  clock.has_fixed_subtree_boundary = true;
  EXPECT_TRUE(clock.sharedBoundary());
  clock.independent_routes = true;
  EXPECT_FALSE(clock.sharedBoundary());
  clock.clock_paths.push_back({.late = 1U, .early = 2U, .timing = {.slack_ns = -0.1}});
  clocks.back().clock_paths.push_back({.late = 3U, .early = 4U, .timing = {.slack_ns = -0.2}});
  clocks.back().clock_paths.push_back({.late = 4U, .early = 3U, .timing = {.slack_ns = -0.3}, .kind = FastStaTimingCheckKind::kHold});
  const auto before = MeasureClockWns(clocks);
  EXPECT_TRUE(before.valid);
  EXPECT_DOUBLE_EQ(before.setup, -0.2);
  EXPECT_DOUBLE_EQ(before.hold, -0.3);
  clock.clock_paths.front().timing.slack_ns = -0.15;
  EXPECT_DOUBLE_EQ(MeasureClockWns(clocks).setup, before.setup);
  clock.clock_paths.front().timing.slack_ns = -0.25;
  EXPECT_LT(MeasureClockWns(clocks).setup, before.setup);
  clock.clock_paths.front().timing.slack_ns = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(MeasureClockWns(clocks).valid);
}

TEST(UnifiedOpt, DelayGuardDetectsHiddenConnectedMinimum)
{
  TreeFixture fixture;
  fixture.endpoint(fixture.stage(0U, 23), 23);
  const auto early = fixture.endpoint(fixture.stage(0U, 43), 43, 0.01, 0.1);
  const auto late = fixture.endpoint(fixture.stage(0U, 63), 63, 0.01, 0.3);
  fixture.nodes[early].input_pin = BranchName("early");
  fixture.nodes[late].input_pin = BranchName("late");
  ClockEvalState before;
  before.branches = fixture.nodes;
  before.endpoints = ClockTreeModel(fixture.environment, fixture.nodes).window();
  before.clock_paths.push_back({.late = late, .early = early, .timing = {}});
  auto after = before;
  EXPECT_TRUE(PreservesConnectedDelay(before, after, fixture.environment.target_ns));
  after.branches[early].signal.arrival.fill(0.15);
  EXPECT_FALSE(PreservesConnectedDelay(before, after, fixture.environment.target_ns));
  after.branches[early].signal.arrival.fill(0.25);
  EXPECT_TRUE(PreservesConnectedDelay(before, after, fixture.environment.target_ns));
  after.clock_paths.front().late = kNoNode;
  EXPECT_FALSE(PreservesConnectedDelay(before, after, fixture.environment.target_ns));
}

TEST(UnifiedOpt, FundingRespectsHiddenComponentFloorAndReplaysSafeDownsize)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kDelayReduction;
  fixture.environment.has_fixed_subtree_boundary = true;
  fixture.masters[1].liberty.input_cap_pf = 0.04;
  for (auto& table : fixture.masters[3].liberty.timing_arc.delay_tables) {
    table.values = {0.06, 0.26, 0.06, 0.26};
  }
  const auto isolated = fixture.endpoint(0U, 3, 0.01, 0.14);
  const auto fork = fixture.stage(0U, 43, 3U, 9.84);
  fixture.nodes[fork].resize = false;
  const auto donor = fixture.stage(fork, 63, 1U);
  const auto sibling = fixture.stage(fork, 83);
  const auto early = fixture.endpoint(sibling, 83);
  const auto inner = fixture.endpoint(donor, 63, 0.01, 0.5);
  const auto safe = fixture.stage(0U, 103, 1U, 11.0);
  const auto middle = fixture.endpoint(safe, 103);
  const auto late = fixture.endpoint(fixture.stage(0U, 123, 0U, 11.9), 123);
  for (const auto id : {isolated, early, inner, middle, late}) {
    fixture.nodes[id].input_pin = BranchName("pin_" + std::to_string(id));
  }
  ClockEvalState before;
  before.has_fixed_subtree_boundary = true;
  before.branches = fixture.nodes;
  for (const auto id : {inner, middle, late}) {
    before.clock_paths.push_back({.late = id, .early = early, .timing = {}});
  }
  ClockTreeModel unguarded(fixture.environment, fixture.nodes);
  before.endpoints = unguarded.window();
  ASSERT_NEAR(before.endpoints.min[2], 0.2, kTolerance);
  ASSERT_NEAR(unguarded.window(early).latest(), 10.0, kTolerance);
  ASSERT_NEAR(unguarded.window(late).latest(), 12.0, kTolerance);
  ASSERT_TRUE(unguarded.resize(donor, fixture.masters[0], Objective::kSlewFundingDownsize));
  EXPECT_LT(unguarded.window(early).latest(), 10.0 - kTolerance);

  ClockTreeModel tree(fixture.environment, fixture.nodes);
  ASSERT_TRUE(tree.protectConnectedDelay(before));
  tree.captureEdits();
  FundLoadedSlewRecovery(tree);
  EXPECT_EQ(tree.nodes()[donor].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[safe].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_NEAR(tree.window(early).latest(), 10.0, kTolerance);
  const auto edits = tree.takeCapturedEdits();
  ASSERT_EQ(edits.size(), 1U);
  ClockTreeModel replay(fixture.environment, fixture.nodes);
  ASSERT_TRUE(replay.protectConnectedDelay(before));
  ASSERT_TRUE(replay.replayEdit(edits.front(), nullptr));
  auto after = before;
  after.endpoints = replay.window();
  after.branches = replay.nodes();
  EXPECT_TRUE(PreservesConnectedDelay(before, after, fixture.environment.target_ns));
}

TEST(UnifiedOpt, MainGroupAllowsCommonAdvanceButRejectsEarlyOnlyFunding)
{
  for (const bool shared : {false, true}) {
    SCOPED_TRACE(shared);
    TreeFixture fixture;
    fixture.environment.checkpoint = Checkpoint::kDelayReduction;
    fixture.environment.has_fixed_subtree_boundary = true;
    fixture.masters[1].liberty.input_cap_pf = 0.04;
    for (auto& table : fixture.masters[3].liberty.timing_arc.delay_tables) {
      table.values = {0.06, 0.26, 0.06, 0.26};
    }
    fixture.endpoint(0U, 3, 0.01, 0.14);
    const auto fork = fixture.stage(0U, 43, 3U, 9.84);
    const auto donor = fixture.stage(fork, 63, 1U);
    fixture.endpoint(donor, 63, 0.01, 0.5);
    const auto receiver = fixture.stage(fork, 83);
    const auto early = fixture.endpoint(receiver, 83);
    // The smaller donor input advances the fork. Move the late sink off
    // this supply in the negative control, keeping its original arrival.
    const auto late = shared ? fixture.endpoint(receiver, 103, 0.01, 2.0) : fixture.endpoint(fixture.stage(0U, 123, 0U, 11.9), 123);
    fixture.nodes[early].input_pin = BranchName("early");
    fixture.nodes[late].input_pin = BranchName("late");
    ClockEvalState before;
    before.has_fixed_subtree_boundary = true;
    before.branches = fixture.nodes;
    before.clock_paths.push_back({.late = late, .early = early, .timing = {}});
    ClockTreeModel control(fixture.environment, fixture.nodes);
    before.endpoints = control.window();
    const double low = control.window(early).latest();
    const double high = control.window(late).latest();
    ASSERT_TRUE(control.resize(donor, fixture.masters[0], Objective::kSlewFundingDownsize));
    const double advance = low - control.window(early).latest();
    ASSERT_GT(advance, kTimingEpsilonNs);
    ASSERT_NEAR(high - control.window(late).latest(), shared ? advance : 0.0, kTolerance);

    ClockTreeModel tree(fixture.environment, fixture.nodes);
    ASSERT_TRUE(tree.protectConnectedDelay(before));
    EXPECT_EQ(tree.resize(donor, fixture.masters[0], Objective::kSlewFundingDownsize), shared);
    EXPECT_NEAR(tree.window(early).latest(), low - (shared ? advance : 0.0), kTolerance);
    EXPECT_NEAR(tree.window(late).latest(), high - (shared ? advance : 0.0), kTolerance);
    EXPECT_EQ(tree.changed(), shared);
    if (!shared) {
      EXPECT_EQ(tree.lastDownsizeReason(), "connected_window");
    }
  }
}

TEST(UnifiedOpt, RecoveryFiltersMainRiseRegressionHiddenByIsolatedExtrema)
{
  TreeFixture fixture;
  fixture.endpoint(0U);
  fixture.endpoint(0U, 143, 0.01, 4.0);
  const auto removed = fixture.stage(0U, 23);
  const auto early = fixture.endpoint(removed, 23, 0.01, 1.0);
  const auto safe = fixture.stage(0U, 63);
  const auto inner = fixture.endpoint(safe, 63, 0.01, 1.5);
  const auto late = fixture.endpoint(0U, 103, 0.01, 2.0);
  for (const auto id : {early, inner, late}) {
    fixture.nodes[id].input_pin = BranchName("pin_" + std::to_string(id));
  }
  ClockEvalState before;
  before.branches = fixture.nodes;
  before.endpoints = ClockTreeModel(fixture.environment, fixture.nodes).window();
  before.clock_paths = {{.late = late, .early = inner, .timing = {}}, {.late = inner, .early = early, .timing = {}}};
  auto after = before;
  auto& children = after.branches.front().editDriver().children;
  std::ranges::replace(children, removed, early);
  after.branches[early].parent = 0U;
  // The receiver stores the removed driver's arc in its incoming delta.
  after.branches[early].signal = signal(1.0);
  after.branches[removed].editDriver().children.clear();
  after.branches[removed].active = false;
  after.endpoints = ClockTreeModel(fixture.environment, after.branches).window();
  EXPECT_EQ(before.endpoints.min, after.endpoints.min);
  EXPECT_EQ(before.endpoints.max, after.endpoints.max);
  for (auto pass : {Checkpoint::kPowerAreaRecovery, Checkpoint::kPolish}) {
    std::vector<DelayConflict> conflicts;
    ASSERT_FALSE(PreservesMainRise(pass, before, after, fixture.environment.target_ns, &conflicts));
    ASSERT_EQ(conflicts.size(), 1U);
    EXPECT_EQ(conflicts.front().early, early);
    EXPECT_EQ(conflicts.front().late, late);
    std::vector<ClockTreeEdit> edits;
    for (const auto id : {early, safe}) {
      edits.push_back({.kind = EditKind::kResize,
                       .objective = Objective::kFinalDownsize,
                       .target = id,
                       .desired_output = {},
                       .chain_outputs = {},
                       .direct_nodes = {id},
                       .upstream_parent = 0U});
    }
    ExcludeRefinementCulprits(edits, before, after, before.endpoints.latest(), before.endpoints.skew(), false, fixture.environment.target_ns, {}, conflicts);
    ASSERT_EQ(edits.size(), 1U);
    EXPECT_EQ(edits.front().target, safe);
    EXPECT_TRUE(PreservesMainRise(pass, before, before, fixture.environment.target_ns));
  }
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  ClockTreeModel tree(fixture.environment, before.branches);
  tree.protectClockPaths(before.clock_paths, fixture.environment.target_ns);
  EXPECT_FALSE(tree.hasDirectedSkewProgress(before));
}

TEST(UnifiedOpt, FiltersSecondaryGroupConflictWithoutDroppingUnrelatedDrive)
{
  TreeFixture fixture;
  fixture.endpoint(0U);
  const auto early = fixture.endpoint(fixture.stage(0U, 23), 23, 0.01, 1.0);
  const auto late = fixture.endpoint(fixture.stage(0U, 43), 43, 0.01, 3.0);
  const auto middle = fixture.endpoint(fixture.stage(0U, 63), 63, 0.01, 2.0);
  const auto other = fixture.stage(0U, 83);
  const auto low = fixture.endpoint(other, 83, 0.01, 1.0);
  const auto high = fixture.endpoint(fixture.stage(0U, 103), 103, 0.01, 1.5);
  ClockEvalState before;
  for (const auto id : {early, late, middle, low, high}) {
    fixture.nodes[id].input_pin = BranchName("pin_" + std::to_string(id));
  }
  before.branches = fixture.nodes;
  before.endpoints = ClockTreeModel(fixture.environment, fixture.nodes).window();
  before.clock_paths
      = {{.late = late, .early = early, .timing = {}}, {.late = middle, .early = early, .timing = {}}, {.late = high, .early = low, .timing = {}}};
  auto after = before;
  after.branches[low].signal.arrival[2] -= 0.1;
  std::vector<DelayConflict> conflicts;
  ASSERT_FALSE(PreservesConnectedDelay(before, after, fixture.environment.target_ns, &conflicts));
  ASSERT_EQ(conflicts.size(), 1U);
  std::vector<ClockTreeEdit> edits;
  for (const auto id : {other, fixture.nodes[middle].parent}) {
    edits.push_back({.kind = EditKind::kResize,
                     .objective = Objective::kSlewFundingDownsize,
                     .target = id,
                     .desired_output = {},
                     .chain_outputs = {},
                     .direct_nodes = {id},
                     .upstream_parent = 0U});
  }
  ExcludeRefinementCulprits(edits, before, after, before.endpoints.latest(), before.endpoints.skew(), false, fixture.environment.target_ns, {}, conflicts);
  ASSERT_EQ(edits.size(), 1U);
  EXPECT_EQ(edits.front().target, fixture.nodes[middle].parent);
}

TEST(UnifiedOpt, FullyConnectedSkewIncludesUpstreamStages)
{
  TreeFixture fixture;
  const auto early = fixture.endpoint(fixture.stage(0U));
  const auto late = fixture.endpoint(fixture.stage(0U, 23, 0U, 0.25));
  ASSERT_EQ(fixture.nodes[early].signal.arrival, fixture.nodes[late].signal.arrival);
  ClockEvalState clock;
  clock.branches = std::move(fixture.nodes);
  clock.clock_paths.push_back({.late = late, .early = early, .timing = {}});
  clock.late_rise_sinks = 2U;
  clock.endpoints.min[2] = 0.10;
  clock.endpoints.max[2] = 0.35;
  const auto result = reportConnectedTiming(clock, fixture.environment.target_ns);
  ASSERT_EQ(result.connected_groups, 1U);
  ASSERT_EQ(result.unpaired_leaves, 0U);
  ASSERT_TRUE(lateRiseSkew(clock));
  EXPECT_DOUBLE_EQ(result.main_connected_leaf_skew_ns, *lateRiseSkew(clock));
}

TEST(UnifiedOpt, TimingConnectedSkewGroupsIgnoreDisconnectedSinksWithinTheDeadband)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const auto first = fixture.endpoint(fixture.stage(0U, 23), 23);
  const auto second = fixture.endpoint(fixture.stage(0U, 43), 43, 0.01, 0.03);
  const auto third = fixture.endpoint(fixture.stage(0U, 63), 63, 0.01, 0.05);
  const auto isolated = fixture.endpoint(fixture.stage(0U, 83), 83, 0.01, 0.4);
  const std::array paths{
      ClockPathBudget{.late = second, .early = first, .slack_at_zero_skew_ns = 0.10, .timing = {}},
      ClockPathBudget{.late = third, .early = second, .slack_at_zero_skew_ns = 0.10, .timing = {}},
  };
  const auto groups = ClockSkewGroups(paths, fixture.nodes.size());
  EXPECT_EQ(groups[first], groups[second]);
  EXPECT_EQ(groups[second], groups[third]);
  EXPECT_EQ(groups[isolated], kNoNode);

  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  ASSERT_GT(tree.window().skew(), fixture.environment.target_ns);
  EXPECT_TRUE(tree.skewCandidates(4U).empty());
  BalanceClockSkew(tree, std::numeric_limits<double>::infinity());
  EXPECT_FALSE(tree.changed());

  TimingWindow before{.min = {0.0, 0.0, 0.17, 0.17}, .max = {0.0, 0.0, 0.20, 0.20}, .valid = 0b1100};
  auto after = before;
  after.min[2] = 0.14;
  EXPECT_TRUE(PreservesCheckpointTiming(Checkpoint::kPowerAreaRecovery, before, after, fixture.environment.target_ns));
  EXPECT_TRUE(PreservesCheckpointTiming(Checkpoint::kPolish, before, after, fixture.environment.target_ns));
  after.min[2] = 0.12;
  EXPECT_FALSE(PreservesCheckpointTiming(Checkpoint::kPolish, before, after, fixture.environment.target_ns));
}

TEST(UnifiedOpt, SkewBalanceRetainsPathProgressWithAnUnchangedLimitingSkew)
{
  const std::array before{
      ClockPathBudget{.late = 0U, .early = 1U, .timing = {.skew_ns = 0.12, .slack_ns = 0.20}},
      ClockPathBudget{.late = 0U, .early = 2U, .timing = {.skew_ns = 0.11, .slack_ns = 0.20}},
      ClockPathBudget{.late = 3U, .early = 4U, .timing = {.skew_ns = 0.06, .slack_ns = 0.20}},
  };
  const auto groups = ClockSkewGroups(before, 5U);
  constexpr double target_ns = 0.08;
  auto after = before;
  after[0].timing.skew_ns = 0.13;
  after[1].timing.skew_ns = 0.08;
  EXPECT_FALSE(ImprovesConnectedClockPathSkew(before, after, groups, target_ns));
  after[0].timing.skew_ns = 0.12;
  EXPECT_TRUE(ImprovesConnectedClockPathSkew(before, after, groups, target_ns));
  EXPECT_FALSE(ImprovesConnectedClockPathSkew(before, after, groups, std::nullopt));
  after[0].timing.skew_ns = 0.10;
  EXPECT_TRUE(ImprovesConnectedClockPathSkew(before, after, groups, target_ns));
  after[2].timing.skew_ns = 0.07;
  EXPECT_TRUE(ImprovesConnectedClockPathSkew(before, after, groups, target_ns));
  after[2].timing.skew_ns = 0.09;
  EXPECT_FALSE(ImprovesConnectedClockPathSkew(before, after, groups, target_ns));
}

TEST(UnifiedOpt, ConnectedHoldImprovementDoesNotRequireRepairingUnrelatedSetup)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const auto late = fixture.stage(0U, 23);
  const auto capture = fixture.endpoint(late, 23, 0.01, 0.04);
  const auto launch = fixture.endpoint(fixture.stage(0U, 43, 1U), 43);
  const auto unrelated_launch = fixture.endpoint(fixture.stage(0U, 63U), 63);
  const auto unrelated_capture = fixture.endpoint(fixture.stage(0U, 83U), 83);
  const ClockPathBudget hold{.late = capture, .early = launch, .slack_at_zero_skew_ns = 0.06, .timing = {}, .kind = FastStaTimingCheckKind::kHold};
  const ClockPathBudget setup{.late = unrelated_launch, .early = unrelated_capture, .slack_at_zero_skew_ns = -1.0, .timing = {}};
  const std::array paths{setup, hold};
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  const auto candidates = tree.skewCandidates(4U);
  ASSERT_EQ(candidates.size(), 1U);
  EXPECT_EQ(candidates.front().kind, FastStaTimingCheckKind::kHold);
  EXPECT_LT(candidates.front().timing.slack_ns, 0.0);
  EXPECT_TRUE(tree.resize(late, fixture.masters[1], Objective::kBalance));
  EXPECT_TRUE(tree.skewCandidates(4U).empty());

  auto protected_setup = setup;
  protected_setup.early = capture;
  ClockTreeModel protected_tree(fixture.environment, fixture.nodes);
  const std::array conflicting{protected_setup, hold};
  protected_tree.protectClockPaths(conflicting, fixture.environment.target_ns);
  EXPECT_FALSE(protected_tree.resize(late, fixture.masters[1], Objective::kBalance));
}

TEST(UnifiedOpt, BalancesDomainEdgesAcrossLocallyTimedBranches)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const icts::ClockRouteObstructions access{.vertical_blocked = {{100, 120, 140, 160}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  const auto early = fixture.stage(0U, 23, 1U);
  const auto late = fixture.stage(0U, 43);
  fixture.endpoint(early, 23);
  const auto launch = fixture.endpoint(late, 43, 0.01, 0.06);
  const auto capture = fixture.endpoint(late, 43, 0.01, 0.06);
  const std::array paths{ClockPathBudget{.late = capture, .early = launch, .slack_at_zero_skew_ns = 0.1, .kind = FastStaTimingCheckKind::kHold}};
  const double ceiling = fixture.masters[0].liberty.area_um2 + fixture.masters[1].liberty.area_um2;
  ClockTreeModel tree(fixture.environment, fixture.nodes, ceiling);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  const auto before = tree.window();
  ASSERT_GT(before.skew(), fixture.environment.target_ns);
  ASSERT_TRUE(tree.skewCandidates(2U).empty());
  BalanceClockSkew(tree, ceiling);
  EXPECT_LT(tree.window().skew(), before.skew());
  EXPECT_LE(tree.window().latest(), before.latest() + kTolerance);
  EXPECT_EQ(tree.window().generated_depth, before.generated_depth);
  EXPECT_LE(tree.area(), ceiling + kTolerance);
}

TEST(UnifiedOpt, LateSubtreeRepairCannotChainThroughANewFailedCheck)
{
  TreeFixture fixture(0.0, 0.0, 0.01);
  fixture.environment.checkpoint = Checkpoint::kDelayReduction;
  fixture.endpoint(fixture.stage(0U, 23, 1U), 23);
  const auto focus = fixture.stage(0U, 43);
  const auto early = fixture.endpoint(focus, 43);
  fixture.endpoint(focus, 53, 0.01, 0.10);
  const auto first = fixture.endpoint(fixture.stage(0U, 83), 83);
  const auto second = fixture.endpoint(fixture.stage(0U, 123), 123);
  const std::array paths{ClockPathBudget{.late = first, .early = early, .slack_at_zero_skew_ns = 0.0},
                         ClockPathBudget{.late = second, .early = early, .slack_at_zero_skew_ns = 0.0}};
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  EXPECT_FALSE(tree.resizeLateSubtree(focus, fixture.masters[1]));
  EXPECT_EQ(tree.clockPathWork().directed_repairs, 1U);
  EXPECT_GT(tree.clockPathWork().late_paths, 1U);
  EXPECT_FALSE(tree.changed());
  ClockTreeModel paired(fixture.environment, fixture.nodes);
  paired.protectClockPaths(std::span(paths).first(1U), fixture.environment.target_ns);
  paired.captureEdits();
  ASSERT_TRUE(paired.resizeLateSubtree(focus, fixture.masters[1]));
  EXPECT_EQ(paired.clockPathWork().directed_repairs, 1U);
  const auto group = paired.takeCapturedEdits();
  ASSERT_EQ(group.size(), 1U);
  EXPECT_GT(group.front().direct_nodes.size(), 1U);
  ClockTreeModel replay(fixture.environment, fixture.nodes);
  replay.protectClockPaths(std::span(paths).first(1U), fixture.environment.target_ns);
  ASSERT_TRUE(replay.replayEdit(group.front(), nullptr));
  EXPECT_EQ(replay.window().max, paired.window().max);
  EXPECT_EQ(replay.window().min, paired.window().min);
}

TEST(UnifiedOpt, DelayRetrySkipsOnlyTheExhaustedLateSearchOnTheRetainedClock)
{
  TreeFixture fixture;
  const icts::ClockRouteObstructions access{.vertical_blocked = {{100, 120, 140, 160}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  fixture.environment.checkpoint = Checkpoint::kDelayReduction;
  const auto fixed = fixture.stage(0U, 23);
  fixture.nodes[fixed].clock_gate = true;
  fixture.nodes[fixed].generated = fixture.nodes[fixed].move = fixture.nodes[fixed].resize = fixture.nodes[fixed].remove = false;
  fixture.endpoint(fixture.stage(fixed, 43), 43);
  const auto late = fixture.stage(fixed, 63);
  fixture.endpoint(fixture.stage(late, 83), 83);
  fixture.nodes[fixed].editDriver().cap_limit_pf = 0.02;
  for (std::size_t i = 1U; i < fixture.masters.size(); ++i) {
    fixture.masters[i].liberty.input_cap_pf = 0.02;
  }
  LateSubtreeSearch search;
  ClockTreeModel first(fixture.environment, fixture.nodes);
  AccelerateLateSubtrees(first, {}, &search);
  ASSERT_TRUE(search.exhausted);
  ASSERT_GT(first.clockPathWork().late_trials, 0U);
  ClockTreeModel retry(fixture.environment, fixture.nodes);
  AccelerateLateSubtrees(retry, {}, &search);
  EXPECT_EQ(retry.clockPathWork().late_trials, 0U);

  fixture.nodes[fixed].editDriver().cap_limit_pf = 0.05;
  ClockTreeModel changed(fixture.environment, fixture.nodes);
  LateSubtreeSearch fresh;
  AccelerateLateSubtrees(changed, {}, &fresh);
  EXPECT_TRUE(changed.changed());
  EXPECT_FALSE(fresh.exhausted);
}

TEST(UnifiedOpt, MeasuredCleanupDoesNotSweepUnrelatedViolations)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.preserve_closure_depth = true;
  fixture.masters[0].liberty.output_cap_limit_pf = 0.02;
  const auto first = fixture.stage(fixture.stage(0U, 23, 1U), 103);
  const auto other = fixture.stage(fixture.stage(0U, 223, 1U), 303);
  for (const auto id : {first, other}) {
    fixture.nodes[id].materialized_output_drv = true;
    fixture.endpoint(id, fixture.nodes[id].input.get_x(), 0.06);
  }
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  RepairClockDrv(tree, std::array{first}, true);
  EXPECT_LE(tree.utilization(first, false), 1.0);
  EXPECT_GT(tree.utilization(other, false), 1.0);
  EXPECT_EQ(tree.nodes()[other].driverData().cell, &fixture.masters[0].liberty);
}

TEST(UnifiedOpt, TrimsOnlyMarkedLateBoundaryStages)
{
  TreeFixture fixture;
  const auto peer = fixture.stage(0U, 23);
  fixture.endpoint(peer, 23);
  const auto late = fixture.stage(0U, 63);
  const auto load = fixture.stage(late, 83);
  fixture.endpoint(load, 83);
  ClockTreeModel untouched(fixture.environment, fixture.nodes);
  untouched.trimLateBoundaryDelay();
  EXPECT_FALSE(untouched.changed());
  fixture.nodes[late].boundary_delay = true;
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto before = tree.window();
  tree.trimLateBoundaryDelay();
  EXPECT_LT(tree.window().latest(), before.latest());
  EXPECT_EQ(tree.nodes()[peer].driverData().cell, &fixture.masters[0].liberty);
}

TEST(UnifiedOpt, AcceleratesAnIsolatedLateTrunkWithoutSplittingItsTimingPair)
{
  TreeFixture fixture(0.0, 0.0, 0.07);
  const icts::ClockRouteObstructions access{.vertical_blocked = {{100, 120, 140, 160}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  fixture.environment.checkpoint = Checkpoint::kPolish;
  const auto fixed = fixture.stage(0U, 23);
  auto& boundary = fixture.nodes[fixed];
  boundary.clock_gate = true;
  boundary.generated = boundary.move = boundary.resize = boundary.remove = false;
  const auto early = fixture.endpoint(fixture.stage(fixed, 43), 43);
  const auto trunk = fixture.stage(fixed, 63);
  const auto supply = fixture.stage(trunk, 103);
  const auto short_leg = fixture.stage(supply, 107);
  const auto fork = fixture.stage(short_leg, 147);
  const auto launch = fixture.endpoint(fork, 151);
  const auto capture = fixture.endpoint(fork, 155);
  fixture.nodes[supply].resize = fixture.nodes[fork].resize = false;
  const std::array paths{ClockPathBudget{.late = capture, .early = launch, .slack_at_zero_skew_ns = 0.0, .kind = FastStaTimingCheckKind::kHold},
                         ClockPathBudget{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.0, .kind = FastStaTimingCheckKind::kSetup}};
  ClockTreeModel tree(fixture.environment, fixture.nodes, 11.0);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  const auto before = tree.window();
  const auto early_before = tree.window(early);
  const auto pair_before = tree.window(capture).latest() - tree.window(launch).latest();

  AccelerateLateSubtrees(tree);

  EXPECT_FALSE(tree.nodes()[short_leg].active);
  EXPECT_EQ(tree.nodes()[trunk].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_LT(tree.window().latest(), before.latest());
  EXPECT_EQ(tree.window().min, before.min);
  EXPECT_EQ(tree.window(early).min, early_before.min);
  EXPECT_NEAR(tree.window(capture).latest() - tree.window(launch).latest(), pair_before, kTolerance);
}

TEST(UnifiedOpt, LateTrunkUsesEarlyDriveAreaWhenTheCeilingIsFull)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const auto early = fixture.stage(0U, 23, 1U);
  const auto early_leaf = fixture.stage(early, 43, 1U);
  fixture.endpoint(early_leaf, 43);
  const auto late = fixture.stage(0U, 63);
  const auto late_leaf = fixture.stage(late, 83);
  fixture.endpoint(late_leaf, 83, 0.01, 0.10);
  const double area = 10.0;
  ClockTreeModel tree(fixture.environment, fixture.nodes, area);
  const auto before = tree.window();
  ASSERT_EQ(tree.area(), area);

  ASSERT_TRUE(tree.resizeLateSubtree(late, fixture.masters[1]));

  EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[late].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes().size(), fixture.nodes.size());
  EXPECT_EQ(tree.area(), area);
  EXPECT_GT(tree.window().min[2], before.min[2]);
  EXPECT_LT(tree.window().max[2], before.max[2]);
}

TEST(UnifiedOpt, SkewBalanceSpendsItsSingleDriveStepBeforePadding)
{
  TreeFixture fixture;
  const icts::ClockRouteObstructions access{.vertical_blocked = {{2000, 80, 2100, 120}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const auto fixed = fixture.stage(0U, 23);
  fixture.nodes[fixed].clock_gate = true;
  fixture.nodes[fixed].generated = fixture.nodes[fixed].resize = fixture.nodes[fixed].move = fixture.nodes[fixed].remove = false;
  const auto early = fixture.endpoint(fixture.stage(fixed, 43), 43);
  const auto trunk = fixture.stage(fixed, 63);
  const auto leaf = fixture.stage(trunk, 83);
  fixture.nodes[leaf].resize = fixture.nodes[leaf].remove = false;
  const auto late = fixture.endpoint(leaf, 83);
  const double ceiling = 7.0;
  ClockTreeModel tree(fixture.environment, fixture.nodes, ceiling);
  const ClockPathBudget path{.late = late, .early = early, .slack_at_zero_skew_ns = 0.5, .timing = {}};
  tree.protectClockPaths(std::span(&path, 1U), fixture.environment.target_ns);
  ASSERT_GT(tree.window().skew(), fixture.environment.target_ns);

  BalanceClockSkew(tree, ceiling);

  EXPECT_EQ(tree.nodes()[trunk].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes().size(), fixture.nodes.size());
  EXPECT_EQ(tree.area(), ceiling);
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns);
}

TEST(UnifiedOpt, PaddingMustFitTheDepthOfItsTimedLateLeg)
{
  TreeFixture fixture;
  const auto early = fixture.stage(0U, 23);
  const auto early_child = fixture.stage(early, 43);
  fixture.endpoint(early_child, 43);
  const auto late = fixture.stage(0U, 63);
  const auto late_sink = fixture.endpoint(late, 63, 0.01, 0.15);
  const auto unrelated = fixture.stage(fixture.stage(fixture.stage(0U, 83), 103), 123);
  fixture.endpoint(unrelated, 123);

  const ClockTreeModel tree(fixture.environment, fixture.nodes);
  ASSERT_EQ(tree.generatedDepth(late_sink), 1U);
  EXPECT_FALSE(tree.canPadToDepth(early, tree.generatedDepth(late_sink)));
  EXPECT_FALSE(tree.canPadToDepth(early, 2U));
  EXPECT_TRUE(tree.canPadToDepth(early, 3U));
}

TEST(UnifiedOpt, SkewBalancePadsTheEditableEdgeBelowAMixedDepthFork)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const auto mixed = fixture.stage(0U, 23, 1U);
  const auto shallow = fixture.stage(mixed, 43, 1U);
  const auto shallow_leaf = fixture.stage(shallow, 63, 1U);
  const auto early = fixture.endpoint(shallow_leaf, 63);
  const auto peer = fixture.stage(fixture.stage(fixture.stage(mixed, 83, 1U), 103, 1U), 123, 1U);
  fixture.endpoint(peer, 123, 0.01, 0.10);
  const auto late_leaf = fixture.stage(fixture.stage(fixture.stage(fixture.stage(0U, 143, 1U), 163, 1U), 183, 1U), 203, 1U);
  const auto late = fixture.endpoint(late_leaf, 203, 0.01, 0.17);
  fixture.nodes[shallow_leaf].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.resize = node.move = false;
  }

  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const ClockPathBudget path{.late = late, .early = early, .slack_at_zero_skew_ns = 0.5, .timing = {}};
  tree.protectClockPaths(std::span(&path, 1U), fixture.environment.target_ns);
  const auto before = tree.window();
  ASSERT_FALSE(tree.canPadToDepth(mixed, tree.generatedDepth(late)));
  ASSERT_TRUE(tree.canPadToDepth(shallow, tree.generatedDepth(late)));
  ASSERT_EQ(tree.skewCandidates(1U).size(), 1U);

  BalanceClockSkew(tree, tree.area() + fixture.masters.front().liberty.area_um2);

  ASSERT_EQ(tree.nodes().size(), fixture.nodes.size() + 1U);
  EXPECT_EQ(tree.nodes()[shallow].parent, tree.nodes().size() - 1U);
  EXPECT_TRUE(tree.nodes().back().balancing);
  EXPECT_EQ(tree.generatedDepth(early), tree.generatedDepth(late));
  EXPECT_LT(tree.window().skew(), before.skew());
  EXPECT_LE(tree.window().latest(), before.latest() + kTimingEpsilonNs);
}

TEST(UnifiedOpt, RoutedDriftConsumesOnlyPositiveSlackWithinOneTrack)
{
  constexpr double target = 0.10;
  constexpr double track = 0.000012;
  const ClockPathTiming before{.skew_ns = 0.20, .slack_ns = 0.25};
  const ClockPathTiming moved{.skew_ns = 0.200005, .slack_ns = 0.249991};
  EXPECT_TRUE(before.coversRoutedDrift(moved, before.skew_ns, target, track));
  EXPECT_FALSE(before.coversRoutedDrift(moved, before.skew_ns, target, 0.0));
  EXPECT_FALSE(before.coversRoutedDrift(moved, before.skew_ns, before.skew_ns, track));
  EXPECT_FALSE(before.coversRoutedDrift({0.20002, 0.249991}, before.skew_ns, target, track));
  EXPECT_FALSE(before.coversRoutedDrift({0.200005, 0.24998}, before.skew_ns, target, track));
  const ClockPathTiming tight{.skew_ns = before.skew_ns, .slack_ns = track / 2.0};
  EXPECT_FALSE(tight.coversRoutedDrift({0.200005, -0.000001}, before.skew_ns, target, track));
  EXPECT_FALSE(tight.coversRoutedDrift({0.200005, 0.000001}, before.skew_ns, target, track));
  const ClockPathTiming failing{.skew_ns = before.skew_ns, .slack_ns = -0.000001};
  EXPECT_FALSE(failing.coversRoutedDrift({0.200005, -0.000002}, before.skew_ns, target, track));
}

TEST(UnifiedOpt, ClockPathSlackUsesOppositeAnalysesAndClockSkewUsesMatchingAnalyses)
{
  const ClockPathBudget path{.late_edge = 0U, .early_edge = 1U, .slack_at_zero_skew_ns = 0.30, .timing = {}};
  const TimingValues launch{0.25, 0.0, 0.40, 0.0};
  const TimingValues capture{0.0, 0.16, 0.0, 0.32};
  const auto timing = path.measure(launch, capture);
  EXPECT_NEAR(timing.skew_ns, 0.09, kTolerance);
  EXPECT_NEAR(timing.slack_ns, 0.06, kTolerance);
  EXPECT_TRUE(timing.preserves({.skew_ns = 0.085, .slack_ns = 0.01}, 0.08));
  EXPECT_FALSE(timing.preserves({.skew_ns = 0.085, .slack_ns = -0.01}, 0.08));
  EXPECT_FALSE(timing.preserves({.skew_ns = 0.095, .slack_ns = 0.10}, 0.08));
}

TEST(UnifiedOpt, WideForkProtectsAPairThatLosesClockAndDataMargin)
{
  const ClockPathBudget path{.timing = {.skew_ns = 0.04, .slack_ns = 0.12}};
  ClockPathBudget next{.timing = {.skew_ns = 0.05, .slack_ns = 0.11}, .fork_bound_ns = 0.07};
  EXPECT_TRUE(path.preservesAtCheckpoint(next, 0.08));
  next.fork_bound_ns = 0.12;
  EXPECT_FALSE(path.preservesAtCheckpoint(next, 0.08));
  next.timing.slack_ns = 0.13;
  EXPECT_TRUE(path.preservesAtCheckpoint(next, 0.08));
  next.timing = {.skew_ns = 0.03, .slack_ns = -0.001};
  EXPECT_FALSE(path.preservesAtCheckpoint(next, 0.08));
  next.timing.slack_ns = 0.06;
  EXPECT_TRUE(path.preservesAtCheckpoint(next, 0.08));
  next.fork_bound_ns = 0.07;
  next.timing.slack_ns = -0.001;
  EXPECT_FALSE(path.preservesAtCheckpoint(next, 0.08));
}

TEST(UnifiedOpt, TrunkSizingCanSpendPositiveSlackInsideTheDirectedSkewTarget)
{
  constexpr double target = 0.08;
  const ClockPathBudget incumbent{.timing = {.skew_ns = -0.004, .slack_ns = 0.70}, .fork_bound_ns = 0.12};
  auto trial = incumbent;
  trial.timing = {.skew_ns = -0.002, .slack_ns = 0.698};
  EXPECT_FALSE(incumbent.preservesAtCheckpoint(trial, target));
  EXPECT_TRUE(incumbent.preservesAtCheckpoint(trial, target, true));

  trial.timing.slack_ns = 0.10;
  EXPECT_FALSE(incumbent.preservesAtCheckpoint(trial, target, true));
  trial.timing = {.skew_ns = 0.081, .slack_ns = 0.698};
  EXPECT_FALSE(incumbent.preservesAtCheckpoint(trial, target, true));
}

TEST(UnifiedOpt, LocalEditorEnforcesDivergentForkBoundMatchingCheckpoint)
{
  TreeFixture fixture;
  const auto left = fixture.stage(0U, 23, 1U);
  const auto resized = fixture.stage(left, 43, 1U);
  const auto launch = fixture.endpoint(resized, 43, 0.01, 0.02);
  // A slow sibling under the same fork leg widens fork_bound_ns above target_ns
  // while (launch, capture) itself sits strictly below target_ns (negative skew).
  fixture.endpoint(fixture.stage(left, 63, 1U), 63, 0.01, 0.25);
  const auto right = fixture.stage(0U, 83, 1U);
  const auto capture = fixture.endpoint(fixture.stage(right, 103), 103, 0.01, 0.08);
  const ClockPathBudget check{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.50, .timing = {}};

  for (const auto objective : {Objective::kDownsize, Objective::kEarlyDownsize, Objective::kBalance}) {
    SCOPED_TRACE(static_cast<int>(objective));
    ClockTreeModel unprotected(fixture.environment, fixture.nodes);
    ASSERT_TRUE(unprotected.resize(resized, fixture.masters.front(), objective));

    ClockTreeModel protected_tree(fixture.environment, fixture.nodes);
    protected_tree.protectClockPaths(std::span(&check, 1U), fixture.environment.target_ns);
    EXPECT_FALSE(protected_tree.resize(resized, fixture.masters.front(), objective));
    EXPECT_EQ(protected_tree.nodes()[resized].driverData().cell, &fixture.masters[1].liberty);
  }
}

TEST(UnifiedOpt, SequentialPaddingClosesWideForkAndDropsUnfinishedPadding)
{
  TreeFixture fixture;
  fixture.masters.back().liberty.area_um2 = 35.0;
  const auto left_carrier = fixture.stage(0U, 103);
  const auto right_carrier = fixture.stage(0U, 503);
  fixture.nodes[left_carrier].reconnect = fixture.nodes[right_carrier].reconnect = false;
  const auto left = fixture.stage(left_carrier, 403);
  const auto launch = fixture.endpoint(fixture.stage(left, 423), 423);
  fixture.endpoint(fixture.stage(left, 443), 443, 0.01, 0.02);
  const auto right = fixture.stage(right_carrier, 603);
  fixture.endpoint(fixture.stage(right, 623), 623, 0.01, 0.03);
  const auto capture = fixture.endpoint(fixture.stage(right, 643), 643, 0.01, 0.06);
  const auto late = fixture.stage(0U, 803, fixture.masters.size() - 1U);
  fixture.endpoint(late, 803, 0.01, 0.40);
  for (auto& node : fixture.nodes) {
    node.move = node.resize = false;
  }
  const ClockPathBudget check{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.50, .timing = {}};
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.protectClockPaths(std::span(&check, 1U), fixture.environment.target_ns);
  const double unlimited = std::numeric_limits<double>::infinity();
  auto trial = tree;
  ASSERT_TRUE(trial.insert(left_carrier, std::span(&left, 1U), {203, 101}, Objective::kPadding, unlimited));
  EXPECT_GT(trial.window().skew(), fixture.environment.target_ns);
  EXPECT_FALSE(trial.preservesPaddedClockPaths());
  const double one_stage = trial.area();
  trial.beginPaddingJournal();
  ASSERT_TRUE(trial.insert(right_carrier, std::span(&right, 1U), {553, 101}, Objective::kPadding, unlimited));
  const auto inserted = trial.nodes()[right].parent;
  ASSERT_TRUE(trial.nodes()[inserted].driverData().placement);
  const auto site = *trial.nodes()[inserted].driverData().placement;
  EXPECT_EQ(trial.generatedOverlaps(kNoNode, site), 1U);
  trial.finishPaddingJournal(false);
  EXPECT_EQ(trial.generatedOverlaps(kNoNode, site), 0U);
  EXPECT_DOUBLE_EQ(trial.area(), one_stage);
  EXPECT_FALSE(trial.preservesPaddedClockPaths());
  ASSERT_TRUE(trial.insert(right_carrier, std::span(&right, 1U), {553, 101}, Objective::kPadding, unlimited));
  EXPECT_LE(trial.window().skew(), fixture.environment.target_ns + kTimingEpsilonNs);
  EXPECT_TRUE(trial.preservesPaddedClockPaths());

  auto limited = tree;
  BalanceClockSkew(limited, one_stage);
  EXPECT_EQ(limited.edits(), 0U);
  EXPECT_TRUE(limited.preservesPaddedClockPaths());

  BalanceClockSkew(tree, unlimited);
  EXPECT_EQ(tree.edits(), 2U);
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns + kTimingEpsilonNs);
  EXPECT_TRUE(tree.preservesPaddedClockPaths());
}

TEST(UnifiedOpt, ExcludeRefinementCulpritsPinpointsClockPathViolations)
{
  TreeFixture fixture;
  const auto bad_branch = fixture.stage(0U, 23, 1U);
  const auto launch = fixture.endpoint(bad_branch, 23, 0.01, 0.04);
  const auto capture = fixture.endpoint(fixture.stage(0U, 43, 1U), 43, 0.01, 0.08);
  const auto unrelated = fixture.stage(0U, 63, 1U);
  fixture.endpoint(unrelated, 63, 0.01, 0.05);

  ClockEvalState before;
  before.branches = fixture.nodes;
  before.endpoints.valid = 0xFU;
  before.endpoints.min = {0.0, 0.0, 0.04, 0.04};
  before.endpoints.max = {0.0, 0.0, 0.08, 0.08};
  before.clock_paths = {{.late = launch,
                         .early = capture,
                         .late_edge = 0U,
                         .early_edge = 0U,
                         .slack_at_zero_skew_ns = 0.50,
                         .timing = {.skew_ns = -0.04, .slack_ns = 0.54},
                         .fork_bound_ns = 0.12}};
  ClockEvalState after = before;
  after.clock_paths[0].timing = {.skew_ns = -0.02, .slack_ns = 0.52};
  after.clock_paths[0].fork_bound_ns = 0.12;

  std::vector<ClockTreeEdit> edits{
      {.kind = EditKind::kResize, .objective = Objective::kFinalDownsize, .target = bad_branch, .direct_nodes = {bad_branch}, .upstream_parent = 0U},
      {.kind = EditKind::kResize, .objective = Objective::kFinalDownsize, .target = unrelated, .direct_nodes = {unrelated}, .upstream_parent = 0U},
  };
  ExcludeRefinementCulprits(edits, before, after, 0.08 + kTimingEpsilonNs, 0.08 + kTimingEpsilonNs, true, 0.08);
  ASSERT_EQ(edits.size(), 1U);
  EXPECT_EQ(edits.front().target, unrelated);
}

TEST(UnifiedOpt, ElectricalReplayTracesChangedAncestorsAcrossUneditedRepeaters)
{
  TreeFixture fixture;
  const auto source = fixture.stage(0U, 23);
  const auto repeater = fixture.stage(source, 43);
  const auto supply = fixture.stage(repeater, 63);
  const auto limiting = fixture.endpoint(supply, 83);
  const auto unrelated = fixture.stage(0U, 103);
  const auto other = fixture.stage(unrelated, 123);
  fixture.endpoint(other, 143);
  ClockEvalState before;
  before.branches = fixture.nodes;
  before.endpoints = ClockTreeModel(fixture.environment, fixture.nodes).window();
  auto after = before;
  after.violations.violating_nodes = {limiting, supply};
  std::vector<ClockTreeEdit> edits;
  for (auto id : {source, other}) {
    edits.push_back(
        {.kind = EditKind::kMove, .objective = Objective::kPolish, .target = id, .direct_nodes = {id}, .upstream_parent = fixture.nodes[id].parent});
  }
  ExcludeRefinementCulprits(edits, before, after, before.endpoints.latest(), before.endpoints.skew(), false, 0.08, {}, {}, true);
  ASSERT_EQ(edits.size(), 1U);
  EXPECT_EQ(edits.front().target, other);
}

TEST(UnifiedOpt, IsolatedRiseGainDoesNotMaskAnUnchangedDirectedBottleneck)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const auto early = fixture.endpoint(0U, 23);
  const auto middle = fixture.endpoint(0U, 43, 0.01, 0.25);
  const auto late = fixture.endpoint(0U, 63, 0.01, 0.5);
  const auto isolated = fixture.endpoint(0U, 83, 0.01, 2.0);
  ClockEvalState before;
  before.branches = fixture.nodes;
  before.endpoints = ClockTreeModel(fixture.environment, fixture.nodes).window();
  before.late_rise_sinks = 4U;
  before.clock_paths = {{.late = late, .early = early, .timing = {.skew_ns = 0.5}}, {.late = middle, .early = early, .timing = {.skew_ns = 0.25}}};
  fixture.nodes[isolated].signal = signal(1.5);
  fixture.nodes[middle].signal = signal(0.2);
  const auto progress = [&] {
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    tree.protectClockPaths(before.clock_paths, fixture.environment.target_ns);
    EXPECT_LT(tree.window().max[2], before.endpoints.max[2]);
    return tree.hasDirectedSkewProgress(before);
  };
  EXPECT_FALSE(progress());
  fixture.nodes[late].signal = signal(0.4);
  EXPECT_TRUE(progress());
}

TEST(UnifiedOpt, FilteredReplayExcludesBothWindowAndMeasuredSupplyConflicts)
{
  TreeFixture fixture;
  const auto supply = fixture.stage(0U, 23);
  const auto late = fixture.endpoint(supply, 43);
  const auto sibling = fixture.stage(supply, 63);
  fixture.endpoint(sibling, 83);
  const auto early = fixture.endpoint(fixture.stage(0U, 103), 123);
  const auto limiting = fixture.stage(0U, 143);
  fixture.endpoint(limiting, 163, 0.01, 0.3);
  const auto other_supply = fixture.stage(0U, 183);
  const auto safe = fixture.stage(other_supply, 203);
  fixture.endpoint(safe, 223);
  const auto overloaded = fixture.stage(0U, 243);
  fixture.endpoint(overloaded, 263);
  ClockEvalState measured;
  measured.branches = fixture.nodes;
  measured.endpoints = ClockTreeModel(fixture.environment, fixture.nodes).window();
  measured.clock_paths = {{.late = late, .early = early}};
  const auto before = measured;
  std::vector<ClockTreeEdit> edits;
  measured.violations.violating_nodes.push_back(overloaded);
  for (const auto id : {sibling, limiting, overloaded, safe}) {
    edits.push_back(
        {.kind = EditKind::kMove, .objective = Objective::kPolish, .target = id, .direct_nodes = {id}, .upstream_parent = fixture.nodes[id].parent});
  }
  ExcludeRefinementCulprits(edits, before, measured, 0.3, std::numeric_limits<double>::infinity(), false, 0.08, std::array<std::size_t, 1>{0U});
  ASSERT_EQ(edits.size(), 1U);
  EXPECT_EQ(edits.front().target, safe);
}

TEST(UnifiedOpt, StrengthensEqualSubtreesAsOneCut)
{
  TreeFixture fixture;
  const auto left = fixture.stage(0U);
  const auto right = fixture.stage(0U, 23);
  fixture.endpoint(left);
  fixture.endpoint(right, 23);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.trackSizingEdits();
  const auto before = tree.window().latest();
  ASSERT_NEAR(tree.window(left).latest(), tree.window(right).latest(), kTolerance);
  EXPECT_FALSE(tree.resize(left, fixture.masters[1], Objective::kCriticalDelay));
  EXPECT_FALSE(tree.resize(right, fixture.masters[1], Objective::kCriticalDelay));

  tree.strengthenDelayCuts();
  EXPECT_EQ(tree.nodes()[left].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[right].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 2U);
  EXPECT_LT(tree.window().latest(), before);
}

TEST(UnifiedOpt, DelayReductionStrengthensLateCutAfterPartialTrunkSizing)
{
  TreeFixture fixture;
  fixture.masters[1].liberty.area_um2 = 2.1;
  fixture.environment.masters = std::span(fixture.masters).first(2U);
  fixture.environment.checkpoint = Checkpoint::kDelayReduction;
  const icts::ClockRouteObstructions access{.vertical_blocked = {{100, 120, 140, 160}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  const auto left_trunk = fixture.stage(0U, 23);
  const auto right_trunk = fixture.stage(0U, 63);
  const auto left = fixture.stage(left_trunk, 43);
  const auto right = fixture.stage(right_trunk, 83);
  fixture.endpoint(left, 43);
  fixture.endpoint(right, 83);
  const auto early = fixture.endpoint(0U);
  fixture.nodes[early].signal = signal(0.0);
  for (const auto stage : {left_trunk, right_trunk, left, right}) {
    fixture.nodes[stage].remove = fixture.nodes[stage].move = false;
  }
  const double ceiling = 4.0 * fixture.masters[1].liberty.area_um2;
  ClockTreeModel sized(fixture.environment, fixture.nodes, ceiling);
  ASSERT_TRUE(sized.sizeCriticalTrunks({}, static_cast<unsigned>(Checkpoint::kDelayReduction)));
  ASSERT_EQ(sized.nodes()[left_trunk].driverData().cell, &fixture.masters[1].liberty);
  ASSERT_EQ(sized.nodes()[right_trunk].driverData().cell, &fixture.masters[1].liberty);
  ASSERT_EQ(sized.nodes()[left].driverData().cell, &fixture.masters[0].liberty);
  ASSERT_EQ(sized.nodes()[right].driverData().cell, &fixture.masters[0].liberty);
  ASSERT_GT(sized.window().skew(), fixture.environment.target_ns);

  ClockTreeModel reduced(fixture.environment, fixture.nodes, ceiling);
  OptimizeClockDelay(reduced);
  EXPECT_EQ(reduced.nodes()[left].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(reduced.nodes()[right].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_LT(reduced.window().latest(), sized.window().latest());
  EXPECT_LE(reduced.area(), ceiling + kTolerance);
}

TEST(UnifiedOpt, DelayReductionPreservesBothEarlyEdgesDuringTrunkSizing)
{
  TreeFixture fixture;
  fixture.masters[1].liberty.area_um2 = 2.05;
  fixture.environment.masters = std::span(fixture.masters).first(2U);
  fixture.environment.checkpoint = Checkpoint::kDelayReduction;
  const icts::ClockRouteObstructions access{.vertical_blocked = {{100, 120, 140, 160}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  const auto common = fixture.stage(0U, 23);
  const auto early = fixture.stage(common, 43);
  const auto late = fixture.stage(common, 63);
  fixture.endpoint(early, 44);
  const auto late_trunk = fixture.stage(late, 83);
  fixture.endpoint(late_trunk, 84, 0.01, 0.05);

  for (const auto objective : {Objective::kTrunkSizing, Objective::kLoadedSlewMargin}) {
    SCOPED_TRACE(static_cast<int>(objective));
    auto relaxed = fixture.environment;
    relaxed.target_ns = 1.0;
    ClockTreeModel control(relaxed, fixture.nodes);
    const auto initial = control.window();
    ASSERT_TRUE(control.resize(common, fixture.masters[1], objective));
    EXPECT_LT(control.window().min[2], initial.min[2]);
    EXPECT_LT(control.window().min[3], initial.min[3]);
    EXPECT_LT(control.window().latest(), initial.latest());

    ClockTreeModel tree(fixture.environment, fixture.nodes);
    ASSERT_GT(tree.window().skew(), fixture.environment.target_ns);
    EXPECT_FALSE(tree.resize(common, fixture.masters[1], objective));
    EXPECT_EQ(tree.window().min, initial.min);
    EXPECT_EQ(tree.window().max, initial.max);
    ASSERT_TRUE(tree.resize(late, fixture.masters[1], objective));
    EXPECT_EQ(tree.window().min, initial.min);
    EXPECT_LT(tree.window().skew(), initial.skew());
  }
}

TEST(UnifiedOpt, WeakensEarlyTrunkWithoutSpendingTightDirectedSlack)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const icts::ClockRouteObstructions access{.vertical_blocked = {{100, 120, 140, 160}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  const auto early = fixture.stage(0U, 23, 1U);
  const auto capture = fixture.endpoint(fixture.stage(early, 43), 44);
  const auto late = fixture.stage(0U, 63);
  const auto launch = fixture.endpoint(fixture.stage(late, 83), 84, 0.01, 0.1);

  ClockTreeModel balanced(fixture.environment, fixture.nodes);
  const std::array safe{ClockPathBudget{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.4, .timing = {}}};
  balanced.protectClockPaths(safe, fixture.environment.target_ns);
  const auto before = balanced.window();
  const auto area = balanced.area();
  ASSERT_GT(before.skew(), fixture.environment.target_ns);
  ASSERT_TRUE(balanced.resize(early, fixture.masters[0], Objective::kEarlyDownsize));
  EXPECT_GT(balanced.window().min[2], before.min[2]);
  EXPECT_GT(balanced.window().min[3], before.min[3]);
  EXPECT_LT(balanced.window().skew(), before.skew());
  EXPECT_EQ(balanced.window().max, before.max);
  EXPECT_EQ(balanced.window().generated_depth, before.generated_depth);
  EXPECT_LT(balanced.area(), area);

  ClockTreeModel constrained(fixture.environment, fixture.nodes);
  const std::array tight{safe[0], ClockPathBudget{.late = capture, .early = launch, .slack_at_zero_skew_ns = -0.16, .timing = {}}};
  constrained.protectClockPaths(tight, fixture.environment.target_ns);
  EXPECT_FALSE(constrained.resize(early, fixture.masters[0], Objective::kEarlyDownsize));
  EXPECT_EQ(constrained.edits(), 0U);
  EXPECT_EQ(constrained.window().min, before.min);
  EXPECT_DOUBLE_EQ(constrained.area(), area);
}

TEST(UnifiedOpt, AppliesCalibratedSlackReserveOnlyToChangedWitnesses)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const icts::ClockRouteObstructions access{.vertical_blocked = {{100, 120, 140, 160}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.routing = &routing;
  const auto early = fixture.stage(0U, 23, 1U);
  const auto capture = fixture.endpoint(fixture.stage(early, 43), 44);
  const auto late = fixture.stage(0U, 63);
  const auto launch = fixture.endpoint(fixture.stage(late, 83), 84, 0.01, 0.1);
  const auto fixed_a = fixture.endpoint(0U, 45, 0.01, 0.38);
  const auto fixed_b = fixture.endpoint(0U, 46, 0.01, 0.4);
  const std::array paths{ClockPathBudget{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.0, .timing = {}},
                         ClockPathBudget{.late = fixed_a, .early = fixed_b, .slack_at_zero_skew_ns = -0.1, .timing = {}}};
  for (const auto measured_reserve : {0.02, 0.06}) {
    const std::array reserve{measured_reserve, 0.2};
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    tree.protectClockPaths(paths, fixture.environment.target_ns, reserve);
    const auto before = tree.window();
    const bool accepted = tree.resize(early, fixture.masters[0], Objective::kEarlyDownsize);
    EXPECT_EQ(accepted, measured_reserve < 0.04);
    if (accepted) {
      EXPECT_LT(tree.window().skew(), before.skew());
    } else {
      EXPECT_EQ(tree.window().min, before.min);
    }
  }
}

TEST(UnifiedOpt, TrunkSizingRanksExactArrivalGainByCoveredSinkCount)
{
  TreeFixture fixture;
  const auto small = fixture.stage(0U);
  const auto large = fixture.stage(0U, 23);
  const auto small_leaf = fixture.stage(small);
  const auto large_leaf = fixture.stage(large, 23);
  fixture.endpoint(small_leaf);
  fixture.endpoint(large_leaf, 23);
  fixture.endpoint(large_leaf, 24);
  fixture.endpoint(0U, 0, 0.01, -0.2);
  const double area = fixture.masters[0].liberty.area_um2 * 3 + fixture.masters[1].liberty.area_um2;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes), area);
  tree.sizeCriticalTrunks();
  EXPECT_EQ(tree.nodes()[small].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[large].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.edits(), 1U);
}

TEST(UnifiedOpt, PreBalanceTrunkSizingUsesTheFootprintBelowASingleRoot)
{
  TreeFixture fixture(0.0, 0.0, 0.02);
  fixture.masters[1].liberty.area_um2 = 2.2;
  const auto root = fixture.stage(0U, 23);
  const auto trunk = fixture.stage(root, 43, 0U, 0.1);
  const auto leaf = fixture.stage(trunk, 63, 0U, 0.1);
  for (int x : {63, 64, 65, 66}) {
    fixture.endpoint(leaf, x);
  }
  const auto launch = fixture.endpoint(leaf, 67);
  const auto capture = fixture.endpoint(0U, 3);
  fixture.nodes[root].resize = false;
  const double ceiling = 3.0 * fixture.masters[0].liberty.area_um2 + fixture.masters[1].liberty.area_um2 - fixture.masters[0].liberty.area_um2;
  ClockTreeModel tree(fixture.environment, fixture.nodes, ceiling);
  const std::array paths{ClockPathBudget{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.5, .timing = {}}};
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  const auto initial_delay = tree.window(launch).latest();
  const auto initial_area = tree.area();
  EXPECT_FALSE(tree.resize(root, fixture.masters[1], Objective::kTrunkSizing));

  tree.sizeCriticalTrunks("test_clock", 2U);

  EXPECT_EQ(tree.nodes()[root].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[trunk].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_NEAR(tree.area(), ceiling, kTolerance);
  EXPECT_LT(tree.area() * tree.window(launch).latest(), initial_area * initial_delay);
  EXPECT_TRUE(tree.preservesPaddedClockPaths());
}

TEST(UnifiedOpt, TrunkSizingRejectsPositiveGainWhenAreaIncreasesTheProduct)
{
  TreeFixture fixture;
  const auto trunk = fixture.stage(0U, 23);
  const auto leaf = fixture.stage(trunk, 43);
  fixture.endpoint(leaf, 43, 0.01, 0.2);
  ClockTreeModel tree(fixture.environment, fixture.nodes);

  // This replacement shaves 40 ps off a 400 ps sink arrival at 25% more area.
  const double before_product = tree.area() * tree.window().latest();
  const auto added_area = fixture.masters[1].liberty.area_um2 - fixture.masters[0].liberty.area_um2;
  ASSERT_GT((tree.area() + added_area) * (tree.window().latest() - 0.04), before_product);
  tree.sizeCriticalTrunks();
  EXPECT_EQ(tree.nodes()[trunk].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_DOUBLE_EQ(tree.area() * tree.window().latest(), before_product);
}

TEST(UnifiedOpt, TrunkSizingReplaysSiblingUpgradesAsOnePathSafeEdit)
{
  TreeFixture fixture(0.0, 0.0, 0.02);
  fixture.masters[1].liberty.area_um2 = 2.2;
  const auto left = fixture.stage(0U, 23);
  const auto right = fixture.stage(0U, 63);
  const auto launch = fixture.endpoint(fixture.stage(left, 43), 43);
  const auto capture = fixture.endpoint(fixture.stage(right, 83), 83);
  fixture.endpoint(0U);
  const std::array paths{ClockPathBudget{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.10, .timing = {}},
                         ClockPathBudget{.late = capture, .early = launch, .slack_at_zero_skew_ns = 0.10, .timing = {}}};

  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  tree.captureEdits();
  tree.trackSizingEdits();
  const auto product
      = [&](const ClockTreeModel& model) { return model.area() * (model.window(launch).latest() + model.window(capture).latest() + model.window(0U).min[2]); };
  const auto before = product(tree);
  for (const auto trunk : {left, right}) {
    ClockTreeModel unprotected(fixture.environment, fixture.nodes);
    ASSERT_TRUE(unprotected.resize(trunk, fixture.masters[1], Objective::kTrunkSizing));
    EXPECT_LT(product(unprotected), before);
    EXPECT_FALSE(tree.resize(trunk, fixture.masters[1], Objective::kTrunkSizing));
  }
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_DOUBLE_EQ(product(tree), before);
  EXPECT_TRUE(tree.takeCapturedEdits().empty());

  tree.sizeCriticalTrunks();
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 2U);
  EXPECT_LT(product(tree), before);
  EXPECT_TRUE(tree.preservesPaddedClockPaths());
  const auto edits = tree.takeCapturedEdits();
  ASSERT_EQ(edits.size(), 1U);
  EXPECT_EQ(edits.front().direct_nodes, (std::vector<NodeId>{left, right}));

  ClockTreeModel replay(fixture.environment, fixture.nodes);
  replay.protectClockPaths(paths, fixture.environment.target_ns);
  ASSERT_TRUE(replay.replayEdit(edits.front(), nullptr));
  for (const auto trunk : {left, right}) {
    EXPECT_EQ(tree.nodes()[trunk].driverData().cell, &fixture.masters[1].liberty);
    EXPECT_EQ(replay.nodes()[trunk].driverData().cell, tree.nodes()[trunk].driverData().cell);
  }
  EXPECT_DOUBLE_EQ(product(replay), product(tree));
}

TEST(UnifiedOpt, PreBalanceCouplesTrunksAcrossAFullTrackCapBottleneck)
{
  TreeFixture fixture;
  fixture.masters[0].liberty.output_cap_limit_pf = 0.045;
  fixture.masters[1] = makeMaster("loaded_trunk", 2.25, 0.1, 0.05);
  fixture.masters[2] = makeMaster("fast_trunk", 2.5, 0.005, 0.08);
  fixture.masters[3] = makeMaster("largest_trunk", 3.0, 0.005, 0.09);
  const auto gate = fixture.stage(0U, 11);
  fixture.nodes[gate].generated = fixture.nodes[gate].resize = false;
  fixture.nodes[gate].clock_gate = fixture.nodes[gate].resized_chain_net = true;
  fixture.nodes[gate].editDriver().cap_limit_pf = 0.06;
  const auto parent = fixture.stage(gate, 23);
  const auto child = fixture.stage(parent, 43);
  const auto leaf = fixture.stage(child, 63);
  for (const int x : {63, 64, 65, 66}) {
    fixture.endpoint(leaf, x);
  }
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.trackSizingEdits();
  const auto before = tree.window().latest();
  ASSERT_FALSE(tree.resize(child, fixture.masters[2], Objective::kTrunkSizing));
  ASSERT_FALSE(tree.resize(parent, fixture.masters[1], Objective::kTrunkSizing));
  ASSERT_FALSE(tree.resize(parent, fixture.masters[2], Objective::kTrunkSizing));
  ASSERT_TRUE(tree.sizeCriticalTrunks("clock", 2U));

  EXPECT_EQ(tree.nodes()[parent].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[child].driverData().cell, &fixture.masters[2].liberty);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 2U);
  EXPECT_LT(tree.window().latest(), before);
  EXPECT_LE(tree.nodes()[parent].driverData().full_track_trunk_load_pf, tree.nodes()[parent].driverData().cap_limit_pf);
  EXPECT_TRUE(tree.preservesPaddedClockPaths());
  const auto edits = tree.edits();
  tree.sizeCriticalTrunks("clock", 2U);
  EXPECT_EQ(tree.edits(), edits);
}

TEST(UnifiedOpt, AreaRecoveryKeepsTrunksThatEarnTheirArea)
{
  for (const auto objective : {Objective::kDownsize, Objective::kFinalDownsize, Objective::kSlewFundingDownsize}) {
    for (const std::size_t sinks : {1U, 8U}) {
      SCOPED_TRACE(static_cast<int>(objective));
      SCOPED_TRACE(sinks);
      TreeFixture fixture;
      fixture.masters[1] = makeMaster("strong", 3.0, 0.01);
      const auto trunk = fixture.stage(0U, 23, 1U);
      const auto leaf = fixture.stage(trunk, 43);
      fixture.nodes[leaf].signal = signal(0.01);
      for (std::size_t sink = 0U; sink < sinks; ++sink) {
        fixture.endpoint(leaf, 43);
      }
      const auto early = fixture.endpoint(0U);
      const auto late = fixture.endpoint(0U);
      fixture.nodes[early].signal = signal(0.0);
      fixture.nodes[late].signal = signal(0.5);
      fixture.nodes[trunk].remove = false;
      fixture.nodes[leaf].remove = fixture.nodes[leaf].resize = false;
      ClockTreeModel tree(fixture.environment, fixture.nodes);
      const auto before = tree.window();
      const auto area = tree.area();
      const double before_sum = sinks * 0.11 + 0.5;
      const double after_sum = sinks * 0.20 + 0.5;
      const auto reclaimed = fixture.masters[1].liberty.area_um2 - fixture.masters[0].liberty.area_um2;
      const bool improves_adp = (area - reclaimed) * after_sum < area * before_sum;

      ASSERT_EQ(improves_adp, sinks == 1U);
      EXPECT_EQ(tree.resize(trunk, fixture.masters[0], objective), improves_adp);
      EXPECT_EQ(tree.nodes()[trunk].driverData().cell, &fixture.masters[improves_adp ? 0U : 1U].liberty);
      EXPECT_DOUBLE_EQ(tree.window().latest(), before.latest());
      EXPECT_DOUBLE_EQ(tree.window().skew(), before.skew());

      if (objective != Objective::kSlewFundingDownsize) {
        ClockTreeModel recovered(fixture.environment, fixture.nodes);
        RecoverClockArea(recovered, objective == Objective::kFinalDownsize);
        EXPECT_EQ(recovered.nodes()[trunk].driverData().cell, tree.nodes()[trunk].driverData().cell);
        EXPECT_DOUBLE_EQ(recovered.window().latest(), before.latest());
      }
    }
  }
}

TEST(UnifiedOpt, RejectsCutWhenAreaOutweighsDelayGain)
{
  TreeFixture fixture;
  const auto left = fixture.stage(0U);
  const auto right = fixture.stage(0U, 23);
  const auto left_sink = fixture.endpoint(left, 3, 0.01, 0.1);
  const auto right_sink = fixture.endpoint(right, 23, 0.01, 0.1);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.trackSizingEdits();
  const auto before = tree.window();
  const auto area = tree.area();

  tree.strengthenDelayCuts();
  EXPECT_EQ(tree.nodes()[left].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[right].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.window().min, before.min);
  EXPECT_EQ(tree.window().max, before.max);
  EXPECT_NEAR(tree.window(left_sink).latest(), before.latest(), kTolerance);
  EXPECT_NEAR(tree.window(right_sink).latest(), before.latest(), kTolerance);
  EXPECT_DOUBLE_EQ(tree.area(), area);
  EXPECT_FALSE(tree.changed());
  EXPECT_EQ(tree.sizingEdits(), 0U);
}

TEST(UnifiedOpt, RejectedCutProbesDoNotCountSizingEdits)
{
  TreeFixture fixture;
  fixture.masters[1].liberty.input_cap_pf = 0.025;
  fixture.nodes[0].editDriver().cap_limit_pf = 0.04;
  const auto left = fixture.stage(0U);
  const auto right = fixture.stage(0U, 23);
  fixture.endpoint(left);
  fixture.endpoint(right, 23, 0.01, -0.03);
  // Either resize fits the source cap on its own. The cut tries both, then
  // probes the individual replacements after exceeding the source cap.
  ClockTreeModel single(fixture.environment, fixture.nodes);
  ASSERT_TRUE(single.resize(left, fixture.masters[1], Objective::kCriticalDelay));
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.trackSizingEdits();

  tree.strengthenDelayCuts();

  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_EQ(tree.sizingEdits(), 0U);
  EXPECT_EQ(tree.nodes()[left].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[right].driverData().cell, &fixture.masters[0].liberty);
}

TEST(UnifiedOpt, OrientationPolishCountsOnlyPhysicalEdits)
{
  TreeFixture fixture(0.0, 0.001);
  auto rows = placement();
  rows.rows.front().orientation = CellOrientation::kFN;
  fixture.environment.placement = LocalLegalization::prepareCellEnvironment(rows);
  fixture.nodes[0].editDriver().output = {103, 101};
  const auto stage = fixture.stage(0U, 83);
  fixture.endpoint(stage, 63);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.trackSizingEdits();
  const auto origin = tree.nodes()[stage].driverData().placement->origin;

  ASSERT_TRUE(tree.move(stage, {81, 101}, CellOrientation::kFN, Objective::kPolish));

  EXPECT_EQ(tree.nodes()[stage].driverData().placement->origin, origin);
  EXPECT_EQ(tree.nodes()[stage].driverData().placement->orientation, CellOrientation::kFN);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 0U);
}

TEST(UnifiedOpt, CommonPathPessimismCancelsThirtyLoadedStages)
{
  TreeFixture fixture;
  const auto common = fixture.stage(0U, 2003);
  const auto late = fixture.endpoint(common, 2003);
  const auto early = fixture.endpoint(common, 2103);
  const ClockPathBudget pair{.late = late, .early = early, .slack_at_zero_skew_ns = 0.01};
  const ClockPathBudget self{.late = late, .early = late, .slack_at_zero_skew_ns = 0.01};
  auto parent = NodeId{0};
  for (unsigned i = 0U; i < 30U; ++i) {
    parent = fixture.stage(parent, 103 + 60 * i);
    auto& arrival = fixture.nodes[parent].signal.arrival;
    arrival = {0.125, 0.125, 0.12890625, 0.12890625};
  }
  std::erase(fixture.nodes[0].editDriver().children, common);
  fixture.nodes[parent].editDriver().children.push_back(common);
  fixture.nodes[common].parent = parent;
  const auto fork = FindClockFork(fixture.nodes, late, 33U, early, 33U);
  ASSERT_EQ(fork.ancestor, common);

  Signal common_signal = signal(0.0);
  // Source rise maps to a local fall on both analyses after inversion.
  common_signal.falling = {true, false, true, false};
  ASSERT_TRUE(pair.sharesTransition(common_signal));
  for (auto id = fixture.nodes[common].parent; id != kNoNode; id = fixture.nodes[id].parent) {
    for (std::size_t edge = 0U; edge < common_signal.arrival.size(); ++edge) {
      common_signal.arrival[edge] += fixture.nodes[id].signal.arrival[edge];
    }
  }
  auto from = common_signal.arrival;
  auto to = common_signal.arrival;
  from[2] += 0.125;
  to[0] += 0.125;
  EXPECT_DOUBLE_EQ(pair.measure(from, to, &common_signal.arrival).slack_ns, pair.slack_at_zero_skew_ns);
  EXPECT_DOUBLE_EQ(self.measure(from, from, &from).slack_ns, self.slack_at_zero_skew_ns);
  EXPECT_LT(pair.measure(from, to).slack_ns, 0.0);
  const ClockPathBudget opposite{.late = late, .early = early, .late_edge = 0, .early_edge = 1};
  EXPECT_FALSE(opposite.sharesTransition(common_signal));

  auto baseline = pair;
  baseline.timing = pair.measure(from, to, &common_signal.arrival);
  from[2] += 0.03125;
  const auto regressed = pair.measure(from, to, &common_signal.arrival);
  EXPECT_LT(regressed.slack_ns, 0.0);
  EXPECT_LT(regressed.slack_ns, baseline.timing.slack_ns);
}

TEST(UnifiedOpt, FlatTrialRollbackRestoresBranchesAndAncestorWindows)
{
  TreeFixture fixture(0.0, 0.001);
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.1, 0.3, 0.1, 0.3};
  }
  const auto upper = fixture.stage(0U, 23, 1U);
  const auto parent = fixture.stage(upper, 43, 1U);
  const auto stage = fixture.stage(parent, 63);
  fixture.endpoint(stage, 2063);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto before = tree.nodes();
  const auto area = tree.area();
  tree.beginPaddingJournal();
  ASSERT_TRUE(tree.move(stage, {1063, 101}, std::nullopt, Objective::kCriticalDelay));
  EXPECT_NE(tree.nodes()[upper].timing_revision, before[upper].timing_revision);
  tree.finishPaddingJournal(false);
  ASSERT_EQ(tree.nodes().size(), before.size());
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_EQ(tree.area(), area);
  for (NodeId id = 0U; id < before.size(); ++id) {
    const auto& node = tree.nodes()[id];
    EXPECT_EQ(node.timing_revision, before[id].timing_revision);
    EXPECT_EQ(node.downstream_window, before[id].downstream_window);
    EXPECT_EQ(node.signal.arrival, before[id].signal.arrival);
    EXPECT_EQ(node.signal.slew, before[id].signal.slew);
    EXPECT_EQ(node.input, before[id].input);
    EXPECT_EQ(node.parent, before[id].parent);
    EXPECT_EQ(node.driverData().children, before[id].driverData().children);
    EXPECT_EQ(node.driverData().cap_pf, before[id].driverData().cap_pf);
  }
  EXPECT_TRUE(tree.move(stage, {1063, 101}, std::nullopt, Objective::kCriticalDelay));
}

TEST(UnifiedOpt, CleanupUsesRetainedSlackAtMeasuredEndpoints)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.preserve_closure_depth = true;
  fixture.masters.front().liberty.output_cap_limit_pf = 0.02;
  const auto stage = fixture.stage(0U, 23);
  const auto launch = fixture.endpoint(stage, 23, 0.06, 0.1);
  const auto capture = fixture.endpoint(fixture.stage(0U, 63), 63);
  const std::array measured{ClockPathBudget{.late = launch, .early = capture, .timing = {}, .kind = FastStaTimingCheckKind::kHold}};
  auto baseline = measured;
  baseline.front().timing.slack_ns = -0.01;
  ClockTreeModel local(fixture.environment, fixture.nodes);
  local.protectClockPaths(measured, fixture.environment.target_ns);
  ASSERT_TRUE(local.resize(stage, fixture.masters[1], Objective::kMargin));
  EXPECT_LE(local.utilization(stage, false), 1.0);
  ClockTreeModel protected_tree(fixture.environment, fixture.nodes);
  protected_tree.protectClockPaths(measured, fixture.environment.target_ns, {}, baseline);
  EXPECT_FALSE(protected_tree.resize(stage, fixture.masters[1], Objective::kMargin));
  EXPECT_EQ(protected_tree.nodes()[stage].driverData().cell, &fixture.masters.front().liberty);
}

TEST(UnifiedOpt, CriticalMoveCanImproveLatestAtEqualArea)
{
  TreeFixture fixture(0.0, 0.001);
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.1, 0.3, 0.1, 0.3};
  }
  const auto stage = fixture.stage(0U, 23);
  fixture.endpoint(stage, 2023);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.trackSizingEdits();
  const auto before = tree.window();
  const double area = tree.area();

  ASSERT_TRUE(tree.nodes()[stage].driverData().placement);
  const auto previous = *tree.nodes()[stage].driverData().placement;
  EXPECT_EQ(tree.generatedOverlaps(stage, previous), 0U);
  EXPECT_EQ(tree.generatedOverlaps(kNoNode, previous), 1U);
  auto abutting = previous;
  abutting.origin = abutting.origin + Point<int>{previous.geometry.width_dbu, 0};
  EXPECT_EQ(tree.generatedOverlaps(kNoNode, abutting), 0U);
  tree.beginPaddingJournal();
  ASSERT_TRUE(tree.move(stage, {1023, 101}, std::nullopt, Objective::kCriticalDelay));
  EXPECT_EQ(tree.generatedOverlaps(kNoNode, previous), 0U);
  ASSERT_TRUE(tree.nodes()[stage].driverData().placement);
  const auto moved = *tree.nodes()[stage].driverData().placement;
  EXPECT_EQ(tree.generatedOverlaps(kNoNode, moved), 1U);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 0U);
  EXPECT_DOUBLE_EQ(tree.area(), area);
  EXPECT_LT(tree.window().latest(), before.latest());
  tree.finishPaddingJournal(false);
  EXPECT_EQ(tree.generatedOverlaps(kNoNode, previous), 1U);
  EXPECT_EQ(tree.generatedOverlaps(kNoNode, moved), 0U);
}

TEST(UnifiedOpt, CutContinuesBelowBalancingStage)
{
  TreeFixture fixture;
  fixture.masters[1].liberty.area_um2 = 2.5;
  const auto balancing = fixture.stage(0U);
  fixture.nodes[balancing].balancing = true;
  const auto child = fixture.stage(balancing, 23);
  fixture.endpoint(child, 23);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.captureEdits();
  ASSERT_TRUE(tree.canResize(balancing, fixture.masters[1]));

  tree.strengthenDelayCuts();
  const auto journal = tree.takeCapturedEdits();
  ASSERT_EQ(journal.size(), 1U);
  EXPECT_TRUE(journal.front().delay_cut);
  ClockTreeModel replay(fixture.environment, fixture.nodes);
  ASSERT_TRUE(replay.replayEdit(journal.front(), nullptr));
  EXPECT_EQ(replay.window().max, tree.window().max);
  EXPECT_EQ(tree.nodes()[balancing].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[child].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.edits(), 1U);
}

TEST(UnifiedOpt, CutSkipsStageWithoutALegalPose)
{
  TreeFixture fixture;
  fixture.masters[2].geometry.site_name = "unavailable";
  fixture.masters[3].geometry.site_name = "unavailable";
  const auto blocked = fixture.stage(0U, 3, 1U);
  const auto editable = fixture.stage(0U, 23);
  fixture.endpoint(blocked);
  fixture.endpoint(editable, 23, 0.01, 0.05);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  ASSERT_TRUE(tree.canResize(blocked, fixture.masters[2]));

  tree.strengthenDelayCuts();
  EXPECT_EQ(tree.nodes()[blocked].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[editable].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_LT(tree.window().latest(), before);
}

TEST(UnifiedOpt, GuardsSingleFfAndMacroBeforeSourceClosure)
{
  for (const auto kind : {icts::LoadKind::kSinkFF, icts::LoadKind::kSinkMacro}) {
    Pin source("source");
    source.set_location({3, 101});
    Pin terminal("terminal");
    terminal.set_location({63, 101});
    Net net("root");
    net.set_driver(&source);
    source.set_net(&net);
    terminal.set_net(&net);
    net.add_load(&terminal);
    const clustering::ClusterSynthInput input{
        .root_net = &net,
        .loads = {{.kind = kind, .access_geom = {.point = terminal.get_location()}, .pin_cap_pf = 0.01, .slew_limit_ns = 0.5, .pin = &terminal}},
        .source = {.point = source.get_location(), .cap_limit_pf = 0.2, .slew_ns = {0.05, 0.05}},
        .masters = {makeMaster("buffer", 2.0, 0.1)},
        .route_rc = {.dbu_per_um = 100},
        .obstructions = {},
        .placement = placement(),
        .max_fanout = 8U,
        .max_cap_pf = 0.2,
        .max_slew_ns = 0.5,
        .object_name_prefix = "test",
    };
    const auto tree = clustering::ClusterSynthesizer::build(input);
    ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
    ASSERT_EQ(tree.output.inserted_nets.size(), 1U);
    EXPECT_EQ(tree.output.inserted_nets.front()->get_loads(), (std::vector<Pin*>{&terminal}));
    EXPECT_NE(tree.output.tree_output.root_input_pins.front(), &terminal);
  }
}

TEST(UnifiedOpt, ShortensUnaryAndTwoLoadChainsAndUpsizesCriticalLeaf)
{
  TreeFixture fixture;
  const auto unary = fixture.stage(0U);
  const auto fork = fixture.stage(unary, 23);
  const auto critical = fixture.stage(fork, 43);
  const auto other = fixture.stage(fork, 63);
  fixture.endpoint(critical);
  fixture.endpoint(other, 3, 0.01, -0.02);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  OptimizeClockDelay(tree);
  EXPECT_FALSE(tree.nodes()[unary].active);
  EXPECT_FALSE(tree.nodes()[fork].active);
  EXPECT_EQ(tree.nodes()[critical].driverData().cell->cell_master, "strong");
  EXPECT_TRUE(tree.nodes()[critical].active);
  EXPECT_TRUE(tree.leaf(critical));
  EXPECT_LT(tree.window().latest(), before - 0.19);
}

TEST(UnifiedOpt, RejectsClearRowMoveThatIntroducesDirectMacroCrossing)
{
  TreeFixture fixture(0.0, 0.001);
  const icts::ClockRouteObstructions access{.vertical_blocked = {{80, 135, 120, 170}}};
  const icts::RouteEstimator routing(fixture.routing.rc(), {}, access);
  fixture.environment.checkpoint = Checkpoint::kPolish;
  const Point<int> source{3, 201};
  fixture.nodes[0].editDriver().output = source;
  const auto stage = fixture.stage(0U, 43);
  fixture.endpoint(stage, 203);
  fixture.nodes[fixture.endpoint(0U, 203)].input = {203, 201};
  const Point<int> target{203, 101};
  const Point<int> pin{201, 101};
  const auto input = fixture.nodes[stage].input;
  const std::array loads{icts::ClockLoad{.kind = icts::LoadKind::kBuiltBuffer, .access_geom = {.point = pin}}};
  ASSERT_FALSE(routing.blocksPinAccessMove(input, pin));
  ASSERT_EQ(routing.pinAccessDetours(source, loads, icts::PinAccessLoads::kAll), 0U);
  ASSERT_EQ(routing.pinAccessCrossingUm(source, input), 0.0);
  ASSERT_GT(routing.pinAccessCrossingUm(source, pin), 0.0);
  ClockTreeModel clear(fixture.environment, fixture.nodes);
  ASSERT_TRUE(clear.move(stage, target, std::nullopt, Objective::kPolish));
  ASSERT_EQ(clear.nodes()[stage].input, pin);
  fixture.environment.routing = &routing;
  ClockTreeModel guarded(fixture.environment, fixture.nodes);
  EXPECT_FALSE(guarded.move(stage, target, std::nullopt, Objective::kPolish));
  EXPECT_EQ(guarded.nodes()[stage].input, input);
  EXPECT_FALSE(guarded.changed());
}

TEST(UnifiedOpt, ReplaysLeafDistributionAsOnePhysicalEdit)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kPowerAreaRecovery;
  const auto donor = fixture.stage(0U, 43);
  const auto left = fixture.stage(0U, 23);
  const auto right = fixture.stage(0U, 63);
  const auto a = fixture.endpoint(donor, 23);
  const auto b = fixture.endpoint(donor, 63);
  fixture.endpoint(left, 23);
  fixture.endpoint(right, 63);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.captureEdits();
  ASSERT_TRUE(tree.distributeUnderfilledLeaf(donor));
  const auto journal = tree.takeCapturedEdits();
  ASSERT_EQ(journal.size(), 1U);
  EXPECT_EQ(journal.size(), tree.edits());
  EXPECT_EQ(journal.front().kind, EditKind::kDistributeLeaf);
  ClockTreeModel replay(fixture.environment, fixture.nodes);
  ASSERT_TRUE(replay.replayEdit(journal.front(), nullptr));
  EXPECT_FALSE(replay.nodes()[donor].active);
  EXPECT_EQ(replay.nodes()[a].parent, left);
  EXPECT_EQ(replay.nodes()[b].parent, right);
  EXPECT_EQ(replay.window().max, tree.window().max);
  EXPECT_EQ(replay.area(), tree.area());
  EXPECT_FALSE(replay.replayEdit(journal.front(), nullptr));
  EXPECT_EQ(replay.edits(), 1U);
}

TEST(UnifiedOpt, RecoversEarlyStrengthAndMergesUnderfilledTrunks)
{
  TreeFixture fixture;
  const auto strong = fixture.stage(0U, 3, 1U);
  const auto opposite = fixture.stage(0U);
  const auto a = fixture.stage(strong);
  const auto b = fixture.stage(opposite);
  fixture.endpoint(a);
  fixture.endpoint(b);
  const auto late = fixture.stage(0U);
  const auto late_leaf = fixture.stage(late, 3, 0U, 0.3);
  fixture.endpoint(late_leaf);
  fixture.nodes[late].remove = false;
  fixture.nodes[late_leaf].remove = false;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  const auto area = tree.area();
  RecoverClockArea(tree);
  EXPECT_NEAR(tree.window().latest(), before, kTolerance);
  EXPECT_LT(tree.area(), area);
  EXPECT_EQ(tree.nodes()[strong].driverData().cell->cell_master, "weak");
  EXPECT_FALSE(tree.nodes()[strong].active && tree.nodes()[opposite].active);
}

TEST(UnifiedOpt, AreaRecoveryMergesATrunkAboveHalfFanout)
{
  for (const bool final_recovery : {false, true}) {
    SCOPED_TRACE(final_recovery);
    TreeFixture fixture;
    const auto donor = fixture.stage(0U, 23);
    const auto keeper = fixture.stage(0U, 43);
    fixture.nodes[donor].editDriver().fanout_limit = fixture.nodes[keeper].editDriver().fanout_limit = 4U;
    fixture.nodes[keeper].remove = false;
    const std::array moved{fixture.stage(donor, 63), fixture.stage(donor, 83), fixture.stage(donor, 103)};
    const auto retained = fixture.stage(keeper, 123);
    for (const auto child : moved) {
      fixture.endpoint(child, fixture.nodes[child].driverData().output.get_x());
    }
    fixture.endpoint(retained, 123);
    const auto late = fixture.stage(0U, 143);
    fixture.endpoint(late, 143, 0.01, 0.4);
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    const auto before = tree.window();
    const double area = tree.area();

    const auto& stage = tree.nodes()[donor];
    ASSERT_GT(stage.driverData().children.size(), stage.driverData().fanout_limit / 2U);
    RecoverClockArea(tree, final_recovery);
    EXPECT_FALSE(tree.nodes()[donor].active);
    EXPECT_EQ(tree.nodes()[keeper].driverData().children.size(), tree.nodes()[keeper].driverData().fanout_limit);
    for (const auto child : moved) {
      EXPECT_EQ(tree.nodes()[child].parent, keeper);
    }
    EXPECT_LT(tree.area(), area);
    EXPECT_NEAR(tree.window().latest(), before.latest(), kTolerance);
    EXPECT_LE(tree.window().skew(), before.skew() + kTolerance);
  }
}

TEST(UnifiedOpt, OperatingMarginGuardsFundingAndFinalDownsize)
{
  for (const auto objective : {Objective::kSlewFundingDownsize, Objective::kFinalDownsize}) {
    enum class Case
    {
      kLightLeaf,
      kTrunk,
      kLoadedLeaf
    };
    for (const auto sample : {Case::kLightLeaf, Case::kTrunk, Case::kLoadedLeaf}) {
      SCOPED_TRACE(static_cast<int>(sample));
      TreeFixture fixture(0.1, 0.01);
      auto& weak = fixture.masters.front().liberty;
      for (auto& table : weak.timing_arc.slew_tables)
        table.values = {0.04, 0.64, 0.04, 0.64};
      const auto tier = StageTimingModel::calibrate(fixture.masters, fixture.routing.rc(), fixture.environment.cap_limit_pf, fixture.environment.slew_limit_ns);
      ASSERT_TRUE(tier && tier->reservesAccess());
      fixture.environment.timing = &*tier;
      fixture.environment.checkpoint = objective == Objective::kFinalDownsize ? Checkpoint::kPowerAreaRecovery : Checkpoint::kDelayReduction;
      const auto focus = fixture.stage(0U, 23, 1U);
      const double pin = sample == Case::kLightLeaf ? 0.04 : 0.151;
      if (sample == Case::kTrunk) {
        const auto child = fixture.stage(focus, 45, 1U);
        fixture.nodes[child].editInput().pin_cap_pf = pin;
        fixture.nodes[child].resize = false;
        fixture.endpoint(child, 45);
      } else {
        fixture.endpoint(focus, 43, pin);
      }
      fixture.endpoint(fixture.stage(0U, 73, 1U), 73, 0.01, 0.4);
      ClockTreeModel tree(fixture.environment, fixture.nodes);
      const auto before = tree.window();
      const auto area = tree.area();
      const auto nominal = StageTimingModel::evaluateDriver(weak, {0.05, 0.05}, pin + 0.002, icts::FastStaAnalysisKind::kLate);
      ASSERT_TRUE(nominal);
      EXPECT_LT(nominal->slew_ns[0], fixture.environment.slew_limit_ns);
      EXPECT_LT(nominal->slew_ns[0], tier->masters().front().transition_budget_ns);
      if (sample == Case::kLightLeaf) {
        EXPECT_TRUE(tree.resize(focus, fixture.masters.front(), objective));
        EXPECT_LT(tree.area(), area);
        continue;
      }
      EXPECT_FALSE(tree.resize(focus, fixture.masters.front(), objective));
      EXPECT_EQ(tree.nodes()[focus].driverData().cell, &fixture.masters[1].liberty);
      EXPECT_EQ(tree.edits(), 0U);
      EXPECT_DOUBLE_EQ(tree.area(), area);
      EXPECT_DOUBLE_EQ(tree.window().latest(), before.latest());
      FundLoadedSlewRecovery(tree, 0.0);
      EXPECT_EQ(tree.edits(), 0U);
    }
  }
}

TEST(UnifiedOpt, DownsizesATrunkWithinItsOwnWorkpointAndReceiverAndTimingLimits)
{
  for (const auto objective : {Objective::kDownsize, Objective::kFinalDownsize}) {
    SCOPED_TRACE(static_cast<int>(objective));
    TreeFixture fixture;
    auto& weak = fixture.masters.front().liberty;
    for (auto& table : weak.timing_arc.slew_tables) {
      for (std::size_t input = 0; input < table.axes[0].values.size(); ++input) {
        for (std::size_t load = 0; load < table.axes[1].values.size(); ++load) {
          table.values[input * table.axes[1].values.size() + load] = 0.08 + 0.25 * table.axes[0].values[input] + 0.2 * table.axes[1].values[load];
        }
      }
    }
    const auto timing = StageTimingModel::calibrate(fixture.masters, fixture.routing.rc(), fixture.environment.cap_limit_pf, fixture.environment.slew_limit_ns);
    ASSERT_TRUE(timing.has_value());
    fixture.environment.timing = &*timing;
    fixture.environment.robust_slew_limit_ns = timing->robustSlewLimit();
    const auto focus = fixture.stage(0U, 23, 1U);
    const auto receiver = fixture.stage(focus, 43, 1U);
    const auto endpoint = fixture.endpoint(receiver, 43);
    const auto sibling = fixture.stage(0U, 63, 1U);
    fixture.endpoint(sibling, 63, 0.01, 0.25);
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    const auto before = tree.window();
    const auto area = tree.area();

    ASSERT_TRUE(tree.resize(focus, fixture.masters.front(), objective));
    EXPECT_EQ(tree.nodes()[focus].driverData().cell, &weak);
    EXPECT_GT(tree.lateOutputSlew(focus), timing->robustSlewLimit());
    EXPECT_LE(tree.lateOutputSlew(focus), tree.stageSlewLimit(focus));
    EXPECT_LE(tree.nodes()[receiver].signal.electricalSlew().values[2], tree.nodes()[receiver].inputLimitNs(false));
    EXPECT_LE(tree.nodes()[focus].driverData().full_track_trunk_load_pf, tree.nodes()[focus].driverData().cap_limit_pf);
    EXPECT_LT(tree.area(), area);
    EXPECT_NEAR(tree.window().latest(), before.latest(), kTolerance);
    EXPECT_LE(tree.window().skew(), before.skew() + kTolerance);

    fixture.nodes[receiver].editInput().input_limit_ns = 0.08;
    ClockTreeModel tight_receiver(fixture.environment, fixture.nodes);
    EXPECT_FALSE(tight_receiver.resize(focus, fixture.masters.front(), objective));
    fixture.nodes[receiver].editInput().input_limit_ns = fixture.environment.slew_limit_ns;
    fixture.nodes[endpoint].signal.arrival.fill(0.4);
    ClockTreeModel critical(fixture.environment, fixture.nodes);
    EXPECT_EQ(critical.window(focus).latest(), critical.window().latest());
    EXPECT_FALSE(critical.resize(focus, fixture.masters.front(), objective));
  }
}

TEST(UnifiedOpt, AreaRecoveryRejectsTrunkResizeAboveTheCandidateFullTrackCap)
{
  TreeFixture fixture;
  auto& weak = fixture.masters.front().liberty;
  weak.output_cap_limit_pf = 0.12;
  ClockWireTechnology technology;
  technology.dbu_per_um = fixture.routing.rc().dbu_per_um;
  technology.layers.resize(1);
  technology.layers.front().horizontal = true;
  technology.layers.front().preferred_pitch_dbu = 20;
  technology.layers.front().edge_capacitance_pf_per_um = 0.002;
  const std::array signals{ClockWireRect{3000, 1000, 3200, 1200}};
  const auto occupancy = ClockWireOccupancyMap::build({0, 0, 3200, 1600}, signals, technology);
  ASSERT_TRUE(occupancy.has_value());
  auto rc = fixture.routing.rc();
  rc.coupling_layer = DescribeClockWireCoupling(technology, 0);
  rc.metal_width_um = 0.1;
  const RouteEstimator routing(rc, {}, {}, std::make_shared<const ClockWireOccupancyMap>(*occupancy));
  fixture.environment.routing = &routing;
  const auto timing = StageTimingModel::calibrate(fixture.masters, rc, fixture.environment.cap_limit_pf, fixture.environment.slew_limit_ns);
  ASSERT_TRUE(timing.has_value());
  fixture.environment.timing = &*timing;
  const auto focus = fixture.stage(0U, 23, 1U);
  const auto receiver = fixture.stage(focus, 2023);
  fixture.endpoint(receiver, 2023);
  const auto late = fixture.stage(0U, 43);
  fixture.endpoint(late, 43, 0.01, 0.4);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto& trunk = tree.nodes()[focus];
  EXPECT_LT(std::max(trunk.driverData().cap_pf, trunk.driverData().timing_cap_pf), weak.output_cap_limit_pf);
  EXPECT_GT(trunk.driverData().full_track_trunk_load_pf, weak.output_cap_limit_pf);
  EXPECT_LE(trunk.driverData().full_track_trunk_load_pf, trunk.driverData().cap_limit_pf);
  const double area = tree.area();
  EXPECT_FALSE(tree.resize(focus, fixture.masters.front(), Objective::kFinalDownsize));
  EXPECT_EQ(tree.area(), area);
  EXPECT_EQ(tree.nodes()[focus].driverData().cell, &fixture.masters[1].liberty);
}

TEST(UnifiedOpt, RecoveryRejectsNoncriticalMergeAboveTheExactCoupledCapLimit)
{
  const icts::RouteEstimator grounded({.dbu_per_um = 100, .capacitance_per_um_pf = 0.00015, .timing_capacitance_per_um_pf = 0.00015}, {});
  const icts::RouteEstimator coupled({.dbu_per_um = 100, .capacitance_per_um_pf = 0.00015, .timing_capacitance_per_um_pf = 0.0008}, {});
  TreeFixture fixture;
  fixture.environment.routing = &grounded;
  const auto first = fixture.stage(0U, 8003);
  const auto second = fixture.stage(0U, 8007);
  const auto left = fixture.stage(first, 3);
  const auto right = fixture.stage(second, 16003);
  fixture.endpoint(left, 3);
  fixture.endpoint(right, 16003);
  const auto late = fixture.stage(0U, 3, 0U, 0.3);
  fixture.endpoint(late, 3);
  fixture.nodes[first].editDriver().cap_limit_pf = fixture.nodes[second].editDriver().cap_limit_pf = 0.14;

  ClockTreeModel control(fixture.environment, fixture.nodes);
  RecoverClockArea(control);
  ASSERT_NE(control.nodes()[first].active, control.nodes()[second].active);
  const auto retained = control.nodes()[first].active ? first : second;
  const double margin = fixture.nodes[retained].driverData().cap_limit_pf;
  EXPECT_LT(control.nodes()[retained].driverData().cap_pf, margin);

  fixture.environment.routing = &coupled;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  for (const auto trunk : {first, second}) {
    ASSERT_GT(tree.window().latest() - tree.window(trunk).latest(), tree.environment().target_ns);
    ASSERT_LT(tree.nodes()[trunk].driverData().timing_cap_pf, margin);
  }
  RecoverClockArea(tree);
  EXPECT_TRUE(tree.nodes()[first].active);
  EXPECT_TRUE(tree.nodes()[second].active);
  EXPECT_EQ(tree.nodes()[left].parent, first);
  EXPECT_EQ(tree.nodes()[right].parent, second);
}

TEST(UnifiedOpt, LibraryStageSlewUsesTheCharacterizedCapLimit)
{
  std::array masters{makeMaster("buffer", 1.0, 0.06)};
  for (auto& table : masters.front().liberty.timing_arc.slew_tables) {
    table.values = {0.03, 0.43, 0.03, 0.43};
  }
  const auto loaded = MeasureLibraryStageTiming(masters, 0.16, 0.50);
  const auto reduced = MeasureLibraryStageTiming(masters, 0.12, 0.50);
  const auto limited = MeasureLibraryStageTiming(masters, 0.40, 0.53);
  const auto below_floor = MeasureLibraryStageTiming(masters, 0.02, 0.50);
  masters.front().liberty.output_cap_limit_pf = 0.0;
  const auto unspecified = MeasureLibraryStageTiming(masters, 0.0, 0.50);
  if (!loaded || !reduced || !limited || !below_floor || !unspecified) {
    ADD_FAILURE() << "Library stage calibration failed";
    return;
  }
  const auto slew = [](double cap) -> double { return 0.03 + 2.0 * cap; };
  EXPECT_NEAR(loaded->median_slew_ns, slew(0.16), kTolerance);
  EXPECT_NEAR(loaded->robust_slew_limit_ns, slew(0.16), kTolerance);
  EXPECT_NEAR(reduced->median_slew_ns, slew(0.12), kTolerance);
  EXPECT_NEAR(reduced->robust_slew_limit_ns, slew(0.12), kTolerance);
  EXPECT_NEAR(loaded->fastest_delay_ns, reduced->fastest_delay_ns, kTolerance);
  EXPECT_NEAR(limited->median_slew_ns, slew(0.20), kTolerance);
  EXPECT_NEAR(limited->robust_slew_limit_ns, slew(0.20), kTolerance);
  EXPECT_NEAR(below_floor->median_slew_ns, slew(0.02), kTolerance);
  EXPECT_NEAR(unspecified->median_slew_ns, slew(0.20), kTolerance);
}

TEST(UnifiedOpt, LibrarySlewCeilingRejectsCliffDownsizeAndTriggersElectricalRelief)
{
  TreeFixture fixture;
  for (auto& table : fixture.masters.front().liberty.timing_arc.slew_tables) {
    table.values = {0.03, 0.43, 0.03, 0.43};
  }
  for (auto& table : fixture.masters[1].liberty.timing_arc.slew_tables) {
    table.values = {0.04, 0.24, 0.04, 0.24};
  }
  for (std::size_t i = 2U; i < fixture.masters.size(); ++i) {
    fixture.masters[i].liberty.output_cap_limit_pf = 0.08;
  }
  const auto margins = MeasureLibraryStageTiming(fixture.masters, fixture.environment.cap_limit_pf, fixture.environment.slew_limit_ns);
  const auto tight = MeasureLibraryStageTiming(fixture.masters, fixture.environment.cap_limit_pf, 0.055);
  if (!margins || !tight) {
    ADD_FAILURE() << "Library stage calibration failed";
    return;
  }
  EXPECT_NEAR(margins->median_slew_ns, 0.145, kTolerance);
  EXPECT_NEAR(margins->robust_slew_limit_ns, 0.24, kTolerance);
  EXPECT_NEAR(margins->fastest_delay_ns, 0.06, kTolerance);
  EXPECT_NEAR(tight->robust_slew_limit_ns, 0.05, kTolerance);
  fixture.environment.robust_slew_limit_ns = margins->robust_slew_limit_ns;

  const auto risky = fixture.stage(0U);
  const auto receiver = fixture.endpoint(risky, 3, 0.12);
  fixture.nodes[receiver].editInput().input_limit_ns = margins->robust_slew_limit_ns;
  fixture.nodes[risky].editDriver().output_slew.values.fill(0.25);
  const auto with_headroom = fixture.stage(0U);
  fixture.endpoint(with_headroom, 3, 0.12, -0.1);
  fixture.nodes[with_headroom].editDriver().output_slew.values.fill(0.25);
  const auto early_floor = fixture.stage(0U);
  fixture.endpoint(early_floor, 3, 0.01, -0.15);
  const auto late = fixture.stage(0U);
  fixture.nodes[late].resize = false;
  fixture.endpoint(late, 3, 0.01, 0.075);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  EXPECT_GT(tree.utilization(risky), 1.0);
  EXPECT_LT(tree.nodes()[risky].driverData().cap_pf, tree.nodes()[risky].driverData().cap_limit_pf);
  EXPECT_GT(tree.window().latest() - tree.window(risky).latest(), fixture.environment.target_ns);
  const auto latest = tree.window().latest();
  EXPECT_GT(latest - tree.window(with_headroom).latest(), tree.lateOutputSlew(with_headroom) - margins->robust_slew_limit_ns);
  OptimizeClockDelay(tree);
  EXPECT_LE(tree.window().latest(), latest + kTimingEpsilonNs);
  EXPECT_LE(tree.lateOutputSlew(with_headroom), margins->robust_slew_limit_ns);
  EXPECT_EQ(tree.nodes()[risky].driverData().cell->cell_master, "strong");
  EXPECT_LE(tree.nodes()[risky].driverData().output_slew.values[2], margins->robust_slew_limit_ns);
  EXPECT_FALSE(tree.resize(risky, fixture.masters.front(), Objective::kDownsize));
  RecoverClockArea(tree);
  EXPECT_EQ(tree.nodes()[risky].driverData().cell->cell_master, "strong");
}

TEST(UnifiedOpt, FamilySlewReliefMovesAnExistingDriverWithoutSplittingALegalBranch)
{
  TreeFixture fixture(0.0, 0.001);
  fixture.environment.masters = std::span(fixture.masters).first(1U);
  fixture.environment.robust_slew_limit_ns = 0.14;
  for (auto& table : fixture.masters.front().liberty.timing_arc.slew_tables) {
    table.values = {0.03, 0.43, 0.03, 0.43};
  }
  const auto focus = fixture.stage(0U);
  fixture.endpoint(focus, 3203);
  const auto far = fixture.endpoint(focus, 7203);
  fixture.nodes[focus].editDriver().cap_pf = 0.092;
  fixture.nodes[focus].editDriver().output_slew.values.fill(0.214);
  const auto late = fixture.stage(0U, 43);
  fixture.endpoint(late, 43, 0.01, 0.2);
  const auto before_count = fixture.nodes.size();

  ClockTreeModel movable(fixture.environment, fixture.nodes);
  const auto original_slew = movable.lateOutputSlew(focus);
  const auto original_area = movable.area();
  const auto original_output = movable.nodes()[focus].driverData().output;
  EXPECT_GT(original_slew, fixture.environment.robust_slew_limit_ns);
  EXPECT_LE(movable.utilization(focus, false), 1.0);
  OptimizeClockDelay(movable);
  EXPECT_NE(movable.nodes()[focus].driverData().output, original_output);
  EXPECT_LT(movable.lateOutputSlew(focus), original_slew);
  EXPECT_EQ(movable.nodes().size(), before_count);
  EXPECT_DOUBLE_EQ(movable.area(), original_area);

  fixture.nodes[focus].move = false;
  ClockTreeModel splittable(fixture.environment, fixture.nodes);
  splittable.trackSizingEdits();
  ASSERT_TRUE(splittable.splitBranch(focus, std::span(&far, 1U), {7203, 101}, Objective::kSlewMargin));
  EXPECT_EQ(splittable.edits(), 1U);
  EXPECT_EQ(splittable.sizingEdits(), 0U);
  ClockTreeModel fixed(fixture.environment, std::move(fixture.nodes));
  OptimizeClockDelay(fixed);
  EXPECT_EQ(fixed.nodes().size(), before_count);
  EXPECT_DOUBLE_EQ(fixed.area(), original_area);
  EXPECT_DOUBLE_EQ(fixed.lateOutputSlew(focus), original_slew);
}

TEST(UnifiedOpt, FamilySlewReliefResizesBeforeMovingAndStopsAtTheCeiling)
{
  for (const double ceiling : {0.16, 0.14}) {
    TreeFixture fixture(0.0, 0.001);
    fixture.environment.robust_slew_limit_ns = ceiling;
    const std::array max_load_slew{0.43, 0.37, 0.30, 0.22};
    for (std::size_t strength = 0U; strength < fixture.masters.size(); ++strength) {
      const double slew = max_load_slew.at(strength);
      auto& arc = fixture.masters[strength].liberty.timing_arc;
      for (auto& table : arc.slew_tables) {
        table.values = {0.03, slew, 0.03, slew};
      }
      for (auto& table : arc.delay_tables) {
        std::ranges::fill(table.values, 0.1);
      }
    }
    const auto focus = fixture.stage(0U);
    fixture.endpoint(focus, 3203);
    fixture.endpoint(focus, 7203);
    fixture.nodes[focus].editDriver().cap_pf = 0.092;
    fixture.nodes[focus].editDriver().output_slew.values.fill(0.214);
    const auto late = fixture.stage(0U, 43);
    fixture.endpoint(late, 43, 0.01, 0.2);
    fixture.nodes[late].resize = false;
    const auto count = fixture.nodes.size();
    const auto original_output = fixture.nodes[focus].driverData().output;

    ClockTreeModel movable(fixture.environment, fixture.nodes);
    ASSERT_GT(movable.lateOutputSlew(focus), ceiling);
    ASSERT_LE(movable.utilization(focus, false), 1.0);
    ASSERT_TRUE(movable.move(focus, {7203, 101}, std::nullopt, Objective::kSlewMargin));

    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    OptimizeClockDelay(tree);
    const auto& expected = fixture.masters[ceiling == 0.16 ? 2U : 3U].liberty;
    EXPECT_EQ(tree.nodes()[focus].driverData().cell, &expected);
    EXPECT_EQ(tree.nodes()[focus].driverData().output, original_output);
    EXPECT_LE(tree.lateOutputSlew(focus), ceiling);
    EXPECT_EQ(tree.nodes().size(), count);
    EXPECT_DOUBLE_EQ(tree.area(), expected.area_um2 + fixture.masters.front().liberty.area_um2);
  }
}

TEST(UnifiedOpt, RecoveryEnforcesHardSlewCeilingWithLateSlack)
{
  TreeFixture fixture;
  fixture.environment.robust_slew_limit_ns = 0.125;
  for (auto& table : fixture.masters.front().liberty.timing_arc.slew_tables) {
    table.values = {0.03, 0.43, 0.03, 0.43};
  }
  const auto early = fixture.stage(0U, 3, 1U);
  fixture.endpoint(early, 3, 0.075);
  const auto light = fixture.stage(0U, 23, 1U);
  fixture.endpoint(light, 23, 0.04);
  const auto late = fixture.stage(0U, 43, 1U);
  fixture.endpoint(late, 43, 0.01, 0.14);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  const auto area = tree.area();

  EXPECT_FALSE(tree.resize(early, fixture.masters.front(), Objective::kDownsize));
  EXPECT_FALSE(tree.resize(early, fixture.masters.front(), Objective::kRecovery));
  EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_NEAR(tree.lateOutputSlew(early), 0.05, kTolerance);
  EXPECT_TRUE(tree.resize(light, fixture.masters.front(), Objective::kDownsize));
  EXPECT_LT(tree.lateOutputSlew(light), fixture.environment.robust_slew_limit_ns);
  EXPECT_NEAR(tree.area(), area - 1.0, kTolerance);
  EXPECT_NEAR(tree.window().latest(), before, kTolerance);
}

TEST(UnifiedOpt, LateWireDominatedStagesKeepNominalSlewMargin)
{
  TreeFixture fixture(0.0, 0.001);
  for (auto& table : fixture.masters.front().liberty.timing_arc.slew_tables) {
    table.values = {0.03, 0.43, 0.03, 0.43};
  }
  const auto margins = MeasureLibraryStageTiming(fixture.masters, fixture.environment.cap_limit_pf, fixture.environment.slew_limit_ns);
  if (!margins) {
    ADD_FAILURE() << "Library stage calibration failed";
    return;
  }
  fixture.environment.nominal_slew_ns = margins->median_slew_ns;
  fixture.environment.robust_slew_limit_ns = 0.15;
  const auto loaded = fixture.stage(0U, 3, 1U);
  fixture.endpoint(loaded, 3999, 0.01, 0.07);
  const auto pin_loaded = fixture.stage(0U, 23, 1U);
  fixture.endpoint(pin_loaded, 23, 0.05, 0.035);
  const auto latest = fixture.stage(0U, 43, 1U);
  fixture.endpoint(latest, 43, 0.01, 0.135);
  fixture.nodes[loaded].editDriver().cap_pf = 0.05;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));

  EXPECT_FALSE(tree.resize(loaded, fixture.masters.front(), Objective::kDownsize));
  EXPECT_EQ(tree.nodes()[loaded].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_TRUE(tree.resize(pin_loaded, fixture.masters.front(), Objective::kDownsize));
}

TEST(UnifiedOpt, SecondDelayPassFundsTheBestCouplingSensitivityUpgradeRegardlessOfNominalSlew)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.002}, {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  for (auto& table : fixture.masters[0].liberty.timing_arc.delay_tables) {
    table.values = {0.02, 0.18, 0.02, 0.18};
  }
  for (auto& table : fixture.masters[0].liberty.timing_arc.slew_tables) {
    table.values = {0.03, 0.23, 0.03, 0.23};
  }
  for (auto& table : fixture.masters[1].liberty.timing_arc.delay_tables) {
    table.values = {0.02, 0.16, 0.02, 0.16};
  }
  for (auto& table : fixture.masters[1].liberty.timing_arc.slew_tables) {
    std::ranges::fill(table.values, 0.075);
  }
  for (auto& table : fixture.masters[2].liberty.timing_arc.delay_tables) {
    table.values = {0.06, 0.10, 0.06, 0.10};
  }
  const auto weak_wire = fixture.stage(0U);
  fixture.endpoint(weak_wire, 4003, 0.01, 0.15);
  fixture.nodes[weak_wire].editDriver().cap_pf = 0.05;
  const auto strong_wire = fixture.stage(0U, 23, 1U);
  fixture.endpoint(strong_wire, 2023, 0.01, 0.195);
  fixture.nodes[strong_wire].editDriver().cap_pf = 0.03;
  const auto weak_pin = fixture.stage(0U, 43);
  fixture.endpoint(weak_pin, 43, 0.09, 0.12);
  const auto funding = fixture.stage(0U, 63, 2U);
  fixture.endpoint(funding, 63, 0.01, 0.03);
  const auto earliest = fixture.stage(0U, 103);
  fixture.endpoint(earliest, 103, 0.01, -0.08);
  fixture.nodes[earliest].resize = false;
  const auto latest = fixture.stage(0U, 83);
  fixture.endpoint(latest, 83, 0.01, 0.16);
  fixture.nodes[latest].resize = false;
  for (const auto id : {weak_wire, strong_wire, weak_pin, funding, earliest, latest}) {
    fixture.nodes[id].remove = fixture.nodes[id].move = false;
  }

  for (const double nominal : {0.05, std::numeric_limits<double>::infinity()}) {
    SCOPED_TRACE(nominal);
    fixture.environment.nominal_slew_ns = nominal;
    const ClockTreeModel baseline(fixture.environment, fixture.nodes);
    const auto area = baseline.area();
    const auto timing = baseline.window();
    ClockTreeModel candidate(fixture.environment, fixture.nodes, area);
    const auto weak_response = baseline.couplingResponse(weak_wire, fixture.masters[0].liberty);
    const auto strong_response = baseline.couplingResponse(strong_wire, fixture.masters[1].liberty);
    const auto pin_response = baseline.couplingResponse(weak_pin, fixture.masters[0].liberty);
    if (!weak_response || !strong_response || !pin_response) {
      ADD_FAILURE() << "Coupling response unavailable";
      return;
    }
    EXPECT_GT(weak_response->delay_penalty_ns, strong_response->delay_penalty_ns);
    EXPECT_DOUBLE_EQ(pin_response->delay_penalty_ns, 0.0);

    const auto result = OptimizeClockDelay(candidate, true);
    EXPECT_EQ(candidate.nodes()[weak_wire].driverData().cell, &fixture.masters[2].liberty);
    EXPECT_EQ(candidate.nodes()[strong_wire].driverData().cell, &fixture.masters[1].liberty);
    EXPECT_EQ(candidate.nodes()[weak_pin].driverData().cell, &fixture.masters[0].liberty);
    EXPECT_EQ(candidate.nodes()[funding].driverData().cell, &fixture.masters[0].liberty);
    EXPECT_EQ(result.funding_downsizes, 1U);
    EXPECT_EQ(result.sensitivity_upsizes, 1U);
    EXPECT_NEAR(result.freed_area_um2, result.spent_area_um2, kTolerance);
    EXPECT_GT(result.sensitivity_reduced_ns, 0.0);
    EXPECT_NEAR(candidate.area(), area, kTolerance);
    EXPECT_LE(candidate.window().latest(), timing.latest() + kTolerance);
    EXPECT_LE(candidate.window().skew(), timing.skew() + kTolerance);
  }
}

TEST(UnifiedOpt, SecondDelayCheckpointCanSizeForCouplingAfterMeetingSkew)
{
  constexpr double wire_cap_per_um = 0.001;
  constexpr double coupled_cap_per_um = 2.0 * wire_cap_per_um;
  constexpr int dbu_per_um = 100;
  const icts::RouteEstimator routing({.dbu_per_um = dbu_per_um, .capacitance_per_um_pf = wire_cap_per_um, .timing_capacitance_per_um_pf = coupled_cap_per_um},
                                     {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  auto& weak = fixture.masters.front().liberty;
  const auto& strong = fixture.masters[1].liberty;
  // Give the weak driver a load-sensitive delay and slew. The stronger
  // fixture driver has flat tables, so the extra coupling adds no delay.
  constexpr double unloaded_delay_ns = 0.02;
  constexpr double loaded_delay_ns = 0.18;
  constexpr double unloaded_slew_ns = 0.03;
  constexpr double loaded_slew_ns = 0.23;
  for (auto& table : weak.timing_arc.delay_tables) {
    table.values = {unloaded_delay_ns, loaded_delay_ns, unloaded_delay_ns, loaded_delay_ns};
  }
  for (auto& table : weak.timing_arc.slew_tables) {
    table.values = {unloaded_slew_ns, loaded_slew_ns, unloaded_slew_ns, loaded_slew_ns};
  }
  constexpr NodeId port = 0U;
  constexpr int wire_length_um = 40;
  const auto driver = fixture.stage(port);
  const auto sink = fixture.endpoint(driver, fixture.nodes[driver].driverData().output.get_x() + wire_length_um * dbu_per_um);
  fixture.nodes[driver].editDriver().cap_pf = fixture.nodes[sink].inputData().pin_cap_pf + wire_length_um * wire_cap_per_um;

  const ClockTreeModel baseline(fixture.environment, fixture.nodes);
  ASSERT_FALSE(ExceedsSkewTarget(baseline.window(), fixture.environment.target_ns));
  const auto before = baseline.couplingResponse(driver, weak);
  if (!before) {
    FAIL() << "Coupling response unavailable";
  }
  ASSERT_GT(before->delay_penalty_ns, kTimingEpsilonNs);

  ClockTreeModel without_allowance(fixture.environment, fixture.nodes, baseline.area());
  EXPECT_EQ(RecoverCouplingMargin(without_allowance).sensitivity_upsizes, 0U);
  EXPECT_EQ(without_allowance.nodes()[driver].driverData().cell, &weak);
  EXPECT_DOUBLE_EQ(without_allowance.area(), baseline.area());

  const double area_ceiling = baseline.area() + (strong.area_um2 - weak.area_um2);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes), area_ceiling);
  const auto sizing = RecoverCouplingMargin(tree);
  EXPECT_EQ(sizing.sensitivity_upsizes, 1U);
  EXPECT_GT(sizing.sensitivity_reduced_ns, kTimingEpsilonNs);
  EXPECT_EQ(tree.nodes()[driver].driverData().cell, &strong);
  EXPECT_LE(tree.area(), area_ceiling);
  EXPECT_LE(tree.window().latest(), baseline.window().latest() + kTimingEpsilonNs);
  EXPECT_FALSE(ExceedsSkewTarget(tree.window(), fixture.environment.target_ns));
  const ClockEvalState cp4{.branches = {}, .endpoints = baseline.window(), .violations = {}, .area_um2 = baseline.area(), .clock_paths = {}};
  const ClockEvalState cp5{.branches = {}, .endpoints = tree.window(), .violations = {}, .area_um2 = tree.area(), .clock_paths = {}};
  EXPECT_TRUE(AcceptAreaBudgetedDelayReduction(cp4, cp5, area_ceiling));
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(cp4, cp5, cp4.area_um2));
}

TEST(UnifiedOpt, CouplingSizingRanksByEfficiencyWithinTheThreatClass)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.002}, {});
  for (const bool both_threaten : {false, true}) {
    SCOPED_TRACE(both_threaten);
    TreeFixture fixture;
    fixture.environment.routing = &routing;
    for (auto& table : fixture.masters[0].liberty.timing_arc.delay_tables) {
      table.values = {0.02, 0.18, 0.02, 0.18};
    }
    for (auto& table : fixture.masters[0].liberty.timing_arc.slew_tables) {
      table.values = {0.03, 0.23, 0.03, 0.23};
    }
    const auto threat = fixture.stage(0U, 3);
    fixture.endpoint(threat, 2003, 0.01, 0.14);
    fixture.nodes[threat].editDriver().cap_pf = 0.03;
    const auto higher_efficiency = fixture.stage(0U, 23);
    fixture.endpoint(higher_efficiency, 4023, 0.01, both_threaten ? 0.12 : 0.09);
    fixture.nodes[higher_efficiency].editDriver().cap_pf = 0.05;
    const auto floor = fixture.stage(0U, 43);
    fixture.endpoint(floor, 43, 0.01, -0.03);
    const auto frontier = fixture.stage(0U, 63);
    fixture.endpoint(frontier, 63, 0.01, 0.15);
    fixture.nodes[floor].resize = fixture.nodes[frontier].resize = false;
    for (const auto id : {threat, higher_efficiency, floor, frontier}) {
      fixture.nodes[id].remove = fixture.nodes[id].move = false;
    }

    const ClockTreeModel before(fixture.environment, fixture.nodes);
    const auto frontier_ns = before.window().latest();
    const auto threat_response = before.couplingResponse(threat, fixture.masters.front().liberty);
    const auto other_response = before.couplingResponse(higher_efficiency, fixture.masters.front().liberty);
    if (!threat_response || !other_response) {
      ADD_FAILURE() << "Coupling response unavailable";
      return;
    }
    EXPECT_GT(before.window(threat).latest() + threat_response->delay_penalty_ns, frontier_ns);
    const double other_arrival = before.window(higher_efficiency).latest() + other_response->delay_penalty_ns;
    EXPECT_LT(other_arrival, before.window(threat).latest() + threat_response->delay_penalty_ns);
    EXPECT_EQ(other_arrival > frontier_ns, both_threaten);
    EXPECT_GT(other_response->delay_penalty_ns, threat_response->delay_penalty_ns);
    EXPECT_LT(frontier_ns - before.window(higher_efficiency).latest(), fixture.environment.target_ns);

    const double single_resize_area = fixture.masters[1].liberty.area_um2 - fixture.masters[0].liberty.area_um2;
    ClockTreeModel candidate(fixture.environment, std::move(fixture.nodes), before.area() + single_resize_area);
    const auto result = OptimizeClockDelay(candidate, true);
    EXPECT_EQ(result.sensitivity_upsizes, 1U);
    EXPECT_DOUBLE_EQ(result.spent_area_um2, single_resize_area);
    EXPECT_EQ(candidate.nodes()[threat].driverData().cell, &fixture.masters[both_threaten ? 0U : 1U].liberty);
    EXPECT_EQ(candidate.nodes()[higher_efficiency].driverData().cell, &fixture.masters[both_threaten ? 1U : 0U].liberty);
  }
}

TEST(UnifiedOpt, CouplingResizeAllowsSiblingDelayOnTheNonLimitingEdge)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.002}, {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  fixture.masters[1].liberty.input_cap_pf = 0.015;
  for (auto& table : fixture.masters[0].liberty.timing_arc.delay_tables) {
    table.values = {0.02, 0.18, 0.02, 0.18};
  }
  for (auto& table : fixture.masters[3].liberty.timing_arc.delay_tables) {
    table.values = {0.03, 0.11, 0.03, 0.11};
  }
  const auto parent = fixture.stage(0U, 3, 3U);
  const auto threat = fixture.stage(parent, 23);
  const auto threatened_sink = fixture.endpoint(threat, 3023, 0.01, 0.025);
  fixture.nodes[threatened_sink].signal.arrival[3] -= 0.03;
  const auto sibling = fixture.stage(parent, 43);
  fixture.endpoint(sibling, 43);
  const auto floor = fixture.stage(0U, 63);
  fixture.endpoint(floor, 63, 0.01, -0.03);
  const auto frontier = fixture.stage(0U, 83);
  const auto latest_sink = fixture.endpoint(frontier, 83, 0.01, 0.1);
  fixture.nodes[latest_sink].signal.arrival[3] -= 0.07;

  ClockTreeModel candidate(fixture.environment, fixture.nodes);
  const auto before = candidate.window();
  const auto old_risk = candidate.couplingResponse(threat, fixture.masters[0].liberty);
  if (!old_risk) {
    ADD_FAILURE() << "Coupling response unavailable";
    return;
  }
  ASSERT_GT(candidate.window(threat).latest() + old_risk->delay_penalty_ns, before.latest());
  ASSERT_TRUE(candidate.resize(threat, fixture.masters[1], Objective::kLoadedSlewMargin));
  EXPECT_GT(candidate.window().max[3], before.max[3] + kTimingEpsilonNs);
  EXPECT_DOUBLE_EQ(candidate.window().latest(), before.latest());
  EXPECT_DOUBLE_EQ(candidate.window().skew(), before.skew());

  fixture.nodes[latest_sink].signal.arrival[2] += 0.06;
  ClockTreeModel ordinary(fixture.environment, fixture.nodes);
  EXPECT_FALSE(ordinary.resize(threat, fixture.masters[1], Objective::kLoadedSlewMargin));
  EXPECT_EQ(ordinary.nodes()[threat].driverData().cell, &fixture.masters[0].liberty);
  fixture.nodes[latest_sink].signal.arrival[2] -= 0.06;

  const ClockTreeModel uncapped(fixture.environment, fixture.nodes);
  fixture.nodes[parent].editDriver().cap_limit_pf = uncapped.nodes()[parent].driverData().timing_cap_pf;
  ClockTreeModel capped(fixture.environment, std::move(fixture.nodes));
  EXPECT_FALSE(capped.resize(threat, fixture.masters[1], Objective::kLoadedSlewMargin));
  EXPECT_EQ(capped.nodes()[threat].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_DOUBLE_EQ(capped.area(), uncapped.area());
}

TEST(UnifiedOpt, DownsizingUsesPositiveSlackAndChecksTheExactTimingSensitivity)
{
  TreeFixture fixture;
  const auto early = fixture.stage(0U, 3, 3U);
  fixture.endpoint(early);
  const auto near_critical = fixture.stage(0U, 3, 3U);
  fixture.endpoint(near_critical, 3, 0.01, 0.155);
  const auto late = fixture.stage(0U);
  fixture.endpoint(late, 3, 0.01, 0.14);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  RecoverClockArea(tree);
  EXPECT_EQ(tree.edits(), 2U);
  EXPECT_EQ(tree.nodes()[early].driverData().cell->cell_master, "weak");
  EXPECT_EQ(tree.nodes()[near_critical].driverData().cell->cell_master, "strong");
  EXPECT_FALSE(tree.resize(near_critical, fixture.masters.front(), Objective::kDownsize));
}

TEST(UnifiedOpt, MovesDriverTowardLateLoadAndPromotesSubtree)
{
  TreeFixture fixture(30.0, 0.00015);
  const auto fork = fixture.stage(0U, 403);
  const auto child = fixture.stage(fork, 8003, 0U, 0.14);
  const auto other = fixture.stage(fork, 603);
  fixture.endpoint(child, 8003);
  fixture.endpoint(other, 603);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.trackSizingEdits();
  tree.captureEdits();
  const auto before = tree.window().latest();
  EXPECT_TRUE(tree.move(fork, {4003, 101}, std::nullopt, Objective::kBalance));
  ASSERT_TRUE(tree.reparent(child, 0U));
  const auto journal = tree.takeCapturedEdits();
  ASSERT_EQ(journal.size(), tree.edits());
  ClockTreeModel replay(fixture.environment, fixture.nodes);
  for (const auto& action : journal) {
    ASSERT_TRUE(replay.replayEdit(action, nullptr));
  }
  EXPECT_EQ(replay.nodes()[child].parent, 0U);
  EXPECT_EQ(replay.window().max, tree.window().max);
  EXPECT_EQ(tree.edits(), 2U);
  EXPECT_EQ(tree.sizingEdits(), 0U);
  EXPECT_EQ(tree.nodes()[child].parent, 0U);
  EXPECT_LT(tree.window().latest(), before);
}

TEST(UnifiedOpt, BranchPromotionKeepsReceiversBehindAnEditableFixedClockGate)
{
  for (const bool crosses_gate : {false, true}) {
    TreeFixture fixture(30.0, 0.00015);
    fixture.endpoint(0U, 3);
    fixture.endpoint(0U, 7, 0.01, 0.95);
    const auto upstream = fixture.stage(0U, 23);
    const auto destination = fixture.stage(upstream, 43);
    const auto fork = fixture.stage(destination, 403);
    const auto promoted = fixture.stage(fork, 8003);
    const auto sibling = fixture.stage(fork, 603, 0U, 0.20);
    fixture.endpoint(promoted, 8003);
    fixture.endpoint(sibling, 603);

    // This gate represents a traced cell with a resolved positive-unate clock
    // arc. Its output can be rewired for electrical repair, but the cell
    // itself has no synthesized edit authority.
    auto master = fixture.masters.front().liberty;
    master.clock_gate = FastStaClockGateModel{.clock_port = "A",
                                              .output_port = "Y",
                                              .enable_ports = {"E"},
                                              .test_ports = {},
                                              .state = "M",
                                              .data_expression = "E",
                                              .latch_enable_expression = "!A",
                                              .output_expression = "A & M",
                                              .latch_based = true};
    auto arc = master.timing_arc;
    arc.when = "E";
    master.timing_arcs = {arc};
    auto& boundary = fixture.nodes[crosses_gate ? fork : upstream];
    boundary.editDriver().cell = &master;
    boundary.clock_gate = true;
    boundary.generated = boundary.resize = boundary.move = boundary.remove = boundary.reconnect = false;
    boundary.editDriver().placement.reset();
    boundary.edit_net = crosses_gate;
    if (crosses_gate) {
      boundary.editDriver().cap_limit_pf = 0.018;
    }

    ClockTreeModel tree(fixture.environment, fixture.nodes);
    if (crosses_gate) {
      EXPECT_GT(tree.nodes()[fork].driverData().cap_pf, tree.nodes()[fork].driverData().cap_limit_pf);
    }
    ASSERT_LT(tree.window(promoted).latest(), tree.window().latest() - fixture.environment.target_ns);
    EXPECT_EQ(tree.reparent(promoted, destination, Objective::kCriticalMargin), !crosses_gate);
    EXPECT_EQ(tree.nodes()[promoted].parent, crosses_gate ? fork : destination);
  }
}

TEST(UnifiedOpt, BranchPromotionPreservesTheMuxOutputBoundary)
{
  TreeFixture fixture(30.0, 0.00015);
  const auto fork = fixture.stage(0U, 403);
  const auto child = fixture.stage(fork, 8003, 0U, 0.14);
  const auto other = fixture.stage(fork, 603);
  fixture.endpoint(child, 8003);
  fixture.endpoint(other, 603);
  for (const bool crosses_mux : {false, true}) {
    auto nodes = fixture.nodes;
    nodes[crosses_mux ? fork : 0U].mux_output = true;
    ClockTreeModel tree(fixture.environment, std::move(nodes));
    ASSERT_TRUE(tree.move(fork, {4003, 101}, std::nullopt, Objective::kBalance));
    EXPECT_EQ(tree.reparent(child, 0U), !crosses_mux);
    EXPECT_EQ(tree.nodes()[child].parent, crosses_mux ? fork : 0U);
  }
}

TEST(UnifiedOpt, BalanceMovePreservesTheUpstreamLateSlewMargin)
{
  TreeFixture fixture(30.0, 0.00015);
  for (auto& table : fixture.masters[1].liberty.timing_arc.slew_tables) {
    table.values = {0.03, 0.43, 0.03, 0.43};
  }
  const auto upstream = fixture.stage(0U, 3, 1U);
  const auto fork = fixture.stage(upstream, 403);
  const auto late = fixture.stage(fork, 8003, 0U, 0.14);
  const auto early = fixture.stage(fork, 603);
  fixture.endpoint(late, 8003);
  fixture.endpoint(early, 603);
  const Point<int> trial_site{4003, 101};
  const double robust = 0.06;
  ClockTreeModel uncapped(fixture.environment, fixture.nodes);
  ASSERT_TRUE(uncapped.move(fork, trial_site, std::nullopt, Objective::kBalance));
  ASSERT_GT(uncapped.lateOutputSlew(upstream), robust);
  EXPECT_LT(uncapped.nodes()[upstream].driverData().timing_cap_pf, uncapped.nodes()[upstream].driverData().cap_limit_pf);
  EXPECT_LT(uncapped.lateOutputSlew(upstream), fixture.environment.slew_limit_ns);

  auto guarded_environment = fixture.environment;
  guarded_environment.robust_slew_limit_ns = robust;
  ClockTreeModel guarded(guarded_environment, fixture.nodes);
  ASSERT_LT(guarded.lateOutputSlew(upstream), robust);
  EXPECT_FALSE(guarded.move(fork, trial_site, std::nullopt, Objective::kBalance));
  EXPECT_EQ(guarded.nodes()[fork].driverData().output, fixture.nodes[fork].driverData().output);
  EXPECT_EQ(guarded.edits(), 0U);
}

TEST(UnifiedOpt, DelayReductionKeepsNoncriticalBalancingStage)
{
  TreeFixture fixture;
  const auto balancing = fixture.stage(0U);
  fixture.nodes[balancing].balancing = true;
  const auto early = fixture.stage(balancing);
  fixture.endpoint(early);
  const auto late = fixture.stage(0U, 23);
  fixture.nodes[late].resize = false;
  fixture.endpoint(late, 23, 0.01, 0.14);

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  ASSERT_GT(tree.window(balancing).latest(), before.latest() - tree.environment().target_ns);
  ASSERT_LT(tree.window(balancing).latest(), before.latest() - kTimingEpsilonNs);
  EXPECT_FALSE(tree.bypass(balancing));
  OptimizeClockDelay(tree);
  EXPECT_TRUE(tree.nodes()[balancing].active);
  EXPECT_EQ(tree.window().latest(), before.latest());
  EXPECT_EQ(tree.window().skew(), before.skew());
}

TEST(UnifiedOpt, DelayReductionDoesNotSpendAreaOnBranchesWithSlack)
{
  TreeFixture fixture;
  const auto slack = fixture.stage(0U);
  fixture.endpoint(slack);
  const auto late = fixture.stage(0U, 23);
  fixture.nodes[late].resize = false;
  fixture.endpoint(late, 23, 0.01, 0.05);

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  const auto area = tree.area();
  ASSERT_GT(tree.window(slack).latest(), before.latest() - tree.environment().target_ns);
  ASSERT_LT(tree.window(slack).latest(), before.latest() - kTimingEpsilonNs);
  OptimizeClockDelay(tree);
  EXPECT_EQ(tree.nodes()[slack].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.window().latest(), before.latest());
  EXPECT_EQ(tree.area(), area);
  EXPECT_FALSE(tree.changed());
}

TEST(UnifiedOpt, DelayReductionUpsizesFallCriticalBranchWithLaterRiseArrival)
{
  TreeFixture fixture;
  auto source = makeMaster("source", 5.0, 0.0);
  std::ranges::fill(source.liberty.timing_arc.delay_tables.front().values, 0.7);
  fixture.nodes.front().editDriver().cell = &source.liberty;
  fixture.environment.masters = std::span(fixture.masters).first(2U);
  std::ranges::fill(fixture.masters[1].liberty.timing_arc.delay_tables.front().values, 0.1);
  auto& rise_master = fixture.masters[2];
  for (auto& table : rise_master.liberty.timing_arc.delay_tables) {
    std::ranges::fill(table.values, table.transition == FastStaTransition::kRise ? 0.14 : 0.06);
  }
  const auto rise = fixture.stage(0U, 23, 2U);
  const auto rise_sink = fixture.endpoint(rise, 23);
  fixture.nodes[rise_sink].signal.arrival = {0.14, 0.06, 0.14, 0.06};
  fixture.nodes[rise].resize = false;
  fixture.nodes[rise].remove = false;
  const auto fall = fixture.stage(0U);
  fixture.endpoint(fall);
  fixture.nodes[fall].remove = false;
  fixture.nodes[rise].signal.arrival = fixture.nodes[fall].signal.arrival = {0.7, 0.0, 0.7, 0.0};

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  ASSERT_EQ(tree.window(rise).max[2], before.max[2]);
  ASSERT_LT(tree.window(fall).max[2], before.max[2]);
  ASSERT_EQ(tree.window(fall).max[3], before.max[3]);
  ASSERT_LT(tree.window(rise).max[3], before.max[3]);
  ASSERT_EQ(before.latest(), before.max[2]);

  OptimizeClockDelay(tree);

  const auto after = tree.window();
  EXPECT_EQ(tree.nodes()[fall].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_DOUBLE_EQ(after.max[2], before.max[2]);
  EXPECT_LT(after.max[3], before.max[3] - kTimingEpsilonNs);
  EXPECT_TRUE(before.preservesDelaySkewBudget(after));
  EXPECT_LE(after.skew(), before.skew() + kTimingEpsilonNs);
}

TEST(UnifiedOpt, DelayReductionRelievesGroundedOverloadAtCriticalFork)
{
  TreeFixture fixture;
  const auto trunk = fixture.stage(0U);
  const auto late = fixture.stage(trunk);
  const auto early = fixture.stage(trunk);
  fixture.endpoint(late, 3, 0.01, 0.3);
  fixture.endpoint(early);
  fixture.nodes[trunk].editDriver().cap_limit_pf = 0.04;
  fixture.nodes[trunk].editDriver().cap_pf = 0.038;
  fixture.nodes[trunk].remove = fixture.nodes[trunk].resize = fixture.nodes[trunk].move = false;
  fixture.nodes[early].editInput().pin_cap_pf = 0.028;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  OptimizeClockDelay(tree);
  EXPECT_LE(tree.nodes()[trunk].driverData().cap_pf, tree.nodes()[trunk].driverData().cap_limit_pf);
  EXPECT_EQ(tree.window(0U).endpoints, 2U);
  EXPECT_LT(tree.window().latest(), before);
}

TEST(UnifiedOpt, DelayReductionRelievesCoupledLoadBelowTheGroundedMargin)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.00015, .timing_capacitance_per_um_pf = 0.0008}, {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  const auto trunk = fixture.stage(0U);
  const auto late = fixture.stage(trunk);
  const auto early = fixture.stage(trunk, 8003);
  fixture.endpoint(late, 3, 0.01, 0.3);
  fixture.endpoint(early, 8003);
  fixture.nodes[trunk].editDriver().cap_limit_pf = 0.08;
  fixture.nodes[trunk].editDriver().cap_pf = 0.032;
  fixture.nodes[trunk].remove = fixture.nodes[trunk].resize = fixture.nodes[trunk].move = false;
  // Exercise critical-load reparenting when the margin pass cannot add a stage.
  const double area = ClockTreeModel(fixture.environment, fixture.nodes).area();
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes), area);
  const double margin = tree.nodes()[trunk].driverData().cap_limit_pf;
  const double before = tree.window().latest();

  ASSERT_LT(tree.nodes()[trunk].driverData().cap_pf, margin);
  ASSERT_GT(tree.nodes()[trunk].driverData().timing_cap_pf, margin);
  ASSERT_NEAR(tree.window(trunk).latest(), before, kTolerance);
  OptimizeClockDelay(tree);
  EXPECT_EQ(tree.nodes()[early].parent, 0U);
  EXPECT_EQ(tree.nodes()[late].parent, trunk);
  EXPECT_LT(tree.nodes()[trunk].driverData().timing_cap_pf, margin);
  EXPECT_LE(tree.window().latest(), before);
}

TEST(UnifiedOpt, DelayReductionLeavesLegalCoupledCapOnNoncriticalStage)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.00015, .timing_capacitance_per_um_pf = 0.0008}, {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  const auto loaded = fixture.stage(0U);
  fixture.endpoint(loaded, 10003, 0.01);
  fixture.nodes[loaded].editDriver().cap_pf = 0.025;
  fixture.nodes[loaded].editDriver().cap_limit_pf = 0.095;
  const auto late = fixture.stage(0U, 3, 0U, 0.3);
  fixture.endpoint(late, 3);
  fixture.nodes[late].remove = fixture.nodes[late].resize = fixture.nodes[late].move = false;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  const auto margin = tree.nodes()[loaded].driverData().cap_limit_pf;
  ASSERT_GT(before - tree.window(loaded).latest(), tree.environment().target_ns);
  ASSERT_LT(tree.nodes()[loaded].driverData().cap_pf, margin);
  ASSERT_LE(tree.nodes()[loaded].driverData().timing_cap_pf, margin);

  OptimizeClockDelay(tree);

  EXPECT_EQ(tree.nodes()[loaded].driverData().cell, &fixture.masters.front().liberty);
  EXPECT_LE(tree.nodes()[loaded].driverData().timing_cap_pf, margin);
  EXPECT_NEAR(tree.window().latest(), before, kTolerance);
}

TEST(UnifiedOpt, CoupledLoadPreservesMaterializedDetourCapacitance)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.00015, .timing_capacitance_per_um_pf = 0.0008}, {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  const auto trunk = fixture.stage(0U);
  fixture.endpoint(trunk, 10003, 0.01);
  fixture.nodes[trunk].editDriver().cap_pf = 0.025;
  const ClockTreeModel direct(fixture.environment, fixture.nodes);
  constexpr double detour_cap = 0.02;
  fixture.nodes[trunk].editDriver().cap_pf += detour_cap;
  const ClockTreeModel detoured(fixture.environment, std::move(fixture.nodes));

  ASSERT_GT(direct.nodes()[trunk].driverData().timing_cap_pf, direct.nodes()[trunk].driverData().cap_pf);
  EXPECT_NEAR(detoured.nodes()[trunk].driverData().timing_cap_pf, direct.nodes()[trunk].driverData().timing_cap_pf + detour_cap, kTolerance);
}

TEST(UnifiedOpt, DelayReductionClearsGroundedCapThroughSmallerCuts)
{
  TreeFixture fixture;
  for (auto& master : fixture.masters) {
    for (auto& table : master.liberty.timing_arc.delay_tables) {
      table.axes[1].values.back() = 0.5;
    }
    for (auto& table : master.liberty.timing_arc.slew_tables) {
      table.axes[1].values.back() = 0.5;
    }
  }
  const auto overloaded = fixture.stage(0U);
  fixture.nodes[overloaded].resize = false;
  for (int x : {103, 203, 303, 403, 503, 603}) {
    fixture.endpoint(overloaded, x, 0.061);
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  ASSERT_GT(tree.nodes()[overloaded].driverData().cap_pf, tree.nodes()[overloaded].driverData().cap_limit_pf);
  OptimizeClockDelay(tree);
  EXPECT_GT(tree.edits(), 0U);
  for (const auto id : tree.stageIds()) {
    EXPECT_LE(tree.nodes()[id].driverData().cap_pf, tree.nodes()[id].driverData().cap_limit_pf) << id;
    EXPECT_LE(tree.utilization(id, false), 1.0) << id;
  }
}

TEST(UnifiedOpt, DelayReductionPromotesSlowChildOfRetainedFork)
{
  TreeFixture fixture(30.0, 0.00015);
  const auto fork = fixture.stage(0U, 403);
  const auto slow = fixture.stage(fork, 8003, 0U, 0.14);
  const auto early = fixture.stage(fork, 603);
  fixture.endpoint(slow, 8003);
  fixture.endpoint(early, 603);
  fixture.nodes[fork].remove = fixture.nodes[fork].move = false;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  OptimizeClockDelay(tree);
  EXPECT_TRUE(tree.nodes()[fork].active);
  EXPECT_EQ(tree.nodes()[slow].parent, 0U);
  EXPECT_EQ(tree.nodes()[early].parent, fork);
  EXPECT_LT(tree.window().latest(), before);
}

TEST(UnifiedOpt, FirstBalanceClosesCleanTreeWithoutRecoverySavings)
{
  TreeFixture fixture;
  const auto early = fixture.stage(0U);
  const auto leaf_a = fixture.stage(early);
  const auto leaf_b = fixture.stage(early);
  fixture.endpoint(leaf_a);
  fixture.endpoint(leaf_b);
  const auto late = fixture.stage(0U);
  const auto floor = fixture.stage(late);
  fixture.endpoint(floor, 3, 0.01, 0.3);
  fixture.nodes[late].move = false;
  fixture.nodes[floor].reconnect = false;
  const double unlimited = std::numeric_limits<double>::infinity();
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const ClockEvalState before{.branches = {}, .endpoints = tree.window(), .violations = {}, .area_um2 = tree.area(), .clock_paths = {}};
  ASSERT_GT(before.endpoints.skew(), fixture.environment.target_ns);
  BalanceClockSkew(tree, unlimited);
  const ClockEvalState after{.branches = {}, .endpoints = tree.window(), .violations = {}, .area_um2 = tree.area(), .clock_paths = {}};
  EXPECT_TRUE(AcceptSkewBalance(before, after));
  EXPECT_LE(after.endpoints.skew(), fixture.environment.target_ns);
  EXPECT_GT(after.area_um2, before.area_um2);
  ASSERT_NE(tree.nodes()[early].parent, 0U);
  const auto& shared = tree.nodes()[tree.nodes()[early].parent];
  EXPECT_TRUE(shared.balancing);
  EXPECT_EQ(shared.localWindow().leaf_stages, 2U);
  const auto edits = tree.edits();
  BalanceClockSkew(tree, unlimited);
  EXPECT_EQ(tree.edits(), edits);
}

TEST(UnifiedOpt, DownsizingTheEarlyDriverClosesSkewBeforePadding)
{
  TreeFixture fixture;
  const auto early = fixture.stage(0U, 23, 1U);
  fixture.endpoint(early, 23);
  const auto late = fixture.stage(0U, 43);
  fixture.endpoint(late, 43, 0.01, 0.06);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto before = tree.window();
  const auto area = tree.area();
  ASSERT_GT(before.skew(), fixture.environment.target_ns);

  BalanceClockSkew(tree, std::numeric_limits<double>::infinity());

  EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters.front().liberty);
  EXPECT_EQ(tree.nodes().size(), fixture.nodes.size());
  EXPECT_LT(tree.area(), area);
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns);
  EXPECT_EQ(tree.window().max, before.max);
}

TEST(UnifiedOpt, BalancesAnEditableSubtreeBehindAFixedClockGateWithoutPadding)
{
  TreeFixture fixture;
  for (std::size_t pin = 0U; pin < 4U; ++pin) {
    fixture.endpoint(0U, static_cast<int>(pin * 4U + 3U), 0.01, 0.24);
  }
  const auto gate = fixture.stage(0U, 23, 1U, 0.30);
  fixture.nodes[gate].editDriver().instance = "fixed_clock_gate";
  fixture.nodes[gate].clock_gate = true;
  fixture.nodes[gate].generated = false;
  fixture.nodes[gate].move = false;
  fixture.nodes[gate].resize = false;
  fixture.nodes[gate].remove = false;
  fixture.nodes[gate].reconnect = false;
  fixture.nodes[gate].edit_net = false;
  fixture.nodes[gate].editDriver().placement.reset();

  const auto post_gate = fixture.stage(gate, 43, 1U, 0.40);
  fixture.nodes[post_gate].editDriver().instance = "post_gate_root";
  const auto early = fixture.stage(post_gate, 63, 1U, 0.08);
  const auto late = fixture.stage(post_gate, 83, 1U, 0.16);
  fixture.endpoint(early, 63);
  fixture.endpoint(late, 83);
  for (auto& node : fixture.nodes) {
    node.move = false;
  }
  fixture.nodes[post_gate].resize = false;
  fixture.nodes[early].reconnect = false;
  fixture.nodes[late].reconnect = false;

  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto global_before = tree.window();
  const auto subtree_before = tree.window(post_gate);
  ASSERT_NEAR(subtree_before.skew(), 0.08, kTolerance);
  ASSERT_NEAR(global_before.min[2], 0.30, kTolerance);
  ASSERT_NEAR(global_before.max[2], 1.04, kTolerance);
  ASSERT_GT(global_before.skew(), fixture.environment.target_ns);
  const auto node_count = tree.nodes().size();
  const auto gate_output = tree.nodes()[gate].driverData().output;
  const auto gate_children = tree.nodes()[gate].driverData().children;
  const auto* gate_cell = tree.nodes()[gate].driverData().cell;

  BalanceClockSkew(tree, std::numeric_limits<double>::infinity());

  const auto subtree_after = tree.window(post_gate);
  EXPECT_LT(subtree_after.skew(), subtree_before.skew());
  EXPECT_LE(subtree_after.skew(), fixture.environment.target_ns);
  EXPECT_EQ(tree.nodes().size(), node_count);
  EXPECT_EQ(tree.nodes()[gate].driverData().output, gate_output);
  EXPECT_EQ(tree.nodes()[gate].driverData().children, gate_children);
  EXPECT_EQ(tree.nodes()[gate].driverData().cell, gate_cell);
  EXPECT_EQ(tree.window().skew(), global_before.skew());

  ClockEvalState before{.branches = {},
                        .endpoints = global_before,
                        .violations = {},
                        .area_um2 = tree.area(),
                        .editable_subtrees = {{.root_instance = "post_gate_root", .skew_ns = subtree_before.skew()}}};
  ClockEvalState after{.branches = {},
                       .endpoints = tree.window(),
                       .violations = {},
                       .area_um2 = tree.area(),
                       .editable_subtrees = {{.root_instance = "post_gate_root", .skew_ns = subtree_after.skew()}}};
  EXPECT_FALSE(AcceptSkewBalance(before, after));
  EXPECT_TRUE(AcceptEditableSubtreeSkewBalance(before, after, fixture.environment.target_ns));
}

TEST(UnifiedOpt, PreservesEveryEditableSubtreeBehindAFixedClockGate)
{
  constexpr double target_ns = 0.05;
  // Fixed pins bound global skew. Both editable roots are downstream of the gate.
  ClockEvalState before;
  before.endpoints = {.min = {0.0, 0.0, 0.20, 0.20}, .max = {0.0, 0.0, 0.40, 0.40}, .valid = 12U, .endpoints = 6U};
  before.area_um2 = 12.0;
  before.has_fixed_subtree_boundary = true;
  before.editable_subtrees = {{.root_instance = "first_post_gate_root", .skew_ns = 0.08}, {.root_instance = "second_post_gate_root", .skew_ns = 0.03}};
  auto after = before;
  after.area_um2 = 11.0;
  after.editable_subtrees = {{.root_instance = "second_post_gate_root", .skew_ns = target_ns}, {.root_instance = "first_post_gate_root", .skew_ns = 0.06}};
  const auto accepts = [&](const ClockEvalState& candidate) {
    return std::array{AcceptEditableSubtreeSkewBalance(before, candidate, target_ns),
                      AcceptAreaRecovery(before, candidate, before.endpoints.latest(), target_ns), AcceptFinalAreaRecovery(before, candidate, target_ns)};
  };
  EXPECT_EQ(accepts(after), (std::array{true, true, true}));
  after.editable_subtrees.front().skew_ns = target_ns + 2.0 * kTimingEpsilonNs;
  EXPECT_EQ(accepts(after), (std::array{false, false, false}));
  after.editable_subtrees.front().skew_ns = target_ns;
  after.editable_subtrees.back().skew_ns = before.editable_subtrees.front().skew_ns + 2.0 * kTimingEpsilonNs;
  EXPECT_FALSE(AcceptAreaRecovery(before, after, before.endpoints.latest(), target_ns));
  EXPECT_FALSE(AcceptFinalAreaRecovery(before, after, target_ns));
  after.editable_subtrees.pop_back();
  EXPECT_FALSE(AcceptAreaRecovery(before, after, before.endpoints.latest(), target_ns));
  EXPECT_FALSE(AcceptFinalAreaRecovery(before, after, target_ns));
}

TEST(UnifiedOpt, PaddingSkewBoundCanDifferFromTheCouplingAdjustedTarget)
{
  TreeFixture fixture(0.0, 0.0, 0.05);
  const auto early = fixture.stage(0U, 23);
  fixture.endpoint(early, 23);
  const auto late = fixture.stage(0U, 43);
  fixture.endpoint(late, 43, 0.01, 0.06);
  for (auto& node : fixture.nodes) {
    node.move = node.resize = false;
  }
  ClockTreeModel unpadded(fixture.environment, fixture.nodes);
  ASSERT_GT(unpadded.window().skew(), fixture.environment.target_ns);
  fixture.environment.padding_skew_bound_ns = unpadded.window().skew();
  ClockTreeModel within_bound(fixture.environment, fixture.nodes);

  BalanceClockSkew(within_bound, std::numeric_limits<double>::infinity());

  EXPECT_EQ(within_bound.nodes().size(), fixture.nodes.size());
  EXPECT_EQ(within_bound.window().skew(), unpadded.window().skew());
}

TEST(UnifiedOpt, EarlyDownsizePreservesCoupledElectricalAndTimingLimits)
{
  for (const std::string_view rejected_rule : {"legal", "cap", "output_slew", "receiver_slew", "late"}) {
    SCOPED_TRACE(rejected_rule);
    TreeFixture fixture;
    const icts::RouteEstimator coupled({.dbu_per_um = 100, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.004}, {});
    fixture.environment.routing = &coupled;
    fixture.environment.robust_slew_limit_ns = 0.15;
    fixture.environment.slew_limit_ns = rejected_rule == "output_slew" ? 0.09 : 0.20;
    auto& weak = fixture.masters.front().liberty;
    weak.output_cap_limit_pf = rejected_rule == "cap" ? 0.08 : 0.20;
    for (auto& table : weak.timing_arc.slew_tables) {
      table.values = {0.05, 0.19, 0.05, 0.19};
    }
    const auto early = fixture.stage(0U, 23, 1U);
    const auto receiver = fixture.endpoint(early, 2023);
    if (rejected_rule == "receiver_slew") {
      fixture.nodes[receiver].editInput().input_limit_ns = 0.09;
    }
    const auto late = fixture.stage(0U, 43);
    fixture.endpoint(late, 43, 0.01, rejected_rule == "late" ? -0.02 : 0.06);
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    const auto before = tree.window();
    const bool legal = rejected_rule == "legal";

    EXPECT_EQ(tree.resize(early, fixture.masters.front(), Objective::kEarlyDownsize), legal);
    if (legal) {
      EXPECT_LE(tree.lateOutputSlew(early), fixture.environment.robust_slew_limit_ns);
      EXPECT_LE(tree.lateOutputSlew(early), fixture.environment.slew_limit_ns);
      EXPECT_LT(tree.nodes()[early].driverData().cap_pf, tree.nodes()[early].driverData().timing_cap_pf);
      EXPECT_EQ(tree.window().max, before.max);
    } else {
      EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters[1].liberty);
      EXPECT_EQ(tree.window().max, before.max);
      EXPECT_EQ(tree.edits(), 0U);
    }
  }
}

TEST(UnifiedOpt, EarlyDownsizeCanSpendSiblingDelayGainOnSkew)
{
  TreeFixture fixture;
  fixture.masters[1].liberty.input_cap_pf = 0.04;
  for (auto& table : fixture.masters[3].liberty.timing_arc.delay_tables) {
    table.values = {0.06, 0.46, 0.06, 0.46};
  }
  const auto fork = fixture.stage(0U, 3, 3U);
  const auto early = fixture.stage(fork, 23, 1U);
  const auto sibling = fixture.stage(fork, 43, 2U);
  fixture.endpoint(early, 23);
  fixture.endpoint(sibling, 43, 0.01, 0.2);
  const auto reference = fixture.stage(0U, 63);
  fixture.endpoint(reference, 63, 0.01, 0.205);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  const auto coupled_before = tree.coupledTimingWindows().clock;
  const double sibling_latest = tree.window(sibling).latest();

  ASSERT_TRUE(tree.resize(early, fixture.masters.front(), Objective::kEarlyDownsize));
  const auto after = tree.window();
  const auto coupled_after = tree.coupledTimingWindows().clock;
  EXPECT_LT(tree.window(sibling).latest(), sibling_latest);
  EXPECT_LT(after.latest(), before.latest());
  EXPECT_GT(after.skew(), before.skew() + kTolerance);
  EXPECT_GT(coupled_after.skew(), coupled_before.skew() + kTolerance);
  EXPECT_TRUE(before.preservesDelaySkewBudget(after));
  EXPECT_TRUE(coupled_before.preservesDelaySkewBudget(coupled_after));
}

TEST(UnifiedOpt, AreaRecoveryFallsBackWhenEarlyDownsizeIsRejected)
{
  for (const bool final_recovery : {false, true}) {
    SCOPED_TRACE(final_recovery);
    TreeFixture fixture;
    const icts::RouteEstimator coupled({.dbu_per_um = 100, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.004}, {});
    fixture.environment.routing = &coupled;
    for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
      table.values = {0.01, 0.21, 0.01, 0.21};
    }
    const auto early = fixture.stage(0U, 23, 1U);
    fixture.endpoint(early, 2023);
    const auto late = fixture.stage(0U, 43, 2U);
    fixture.endpoint(late, 43, 0.01, 0.09);
    fixture.nodes[early].remove = false;
    fixture.nodes[late].remove = fixture.nodes[late].resize = false;
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    const auto before = tree.window();
    const double area = tree.area();

    ASSERT_GT(before.latest(), tree.window(early).latest());
    ASSERT_FALSE(tree.resize(early, fixture.masters.front(), Objective::kEarlyDownsize));
    tree.captureEdits();
    RecoverClockArea(tree, final_recovery);
    EXPECT_EQ(tree.edits(), 1U);
    EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters.front().liberty);
    EXPECT_LT(tree.area(), area);
    EXPECT_NEAR(tree.window().latest(), before.latest(), kTolerance);
    const auto edits = tree.takeCapturedEdits();
    ASSERT_EQ(edits.size(), 1U);
    EXPECT_EQ(edits.front().objective, final_recovery ? Objective::kFinalDownsize : Objective::kDownsize);
    ClockTreeModel replay(fixture.environment, std::move(fixture.nodes));
    ASSERT_TRUE(replay.replayEdit(edits.front(), &before));
    EXPECT_EQ(replay.window().max, tree.window().max);
    EXPECT_DOUBLE_EQ(replay.area(), tree.area());
    const ClockEvalState original{.branches = {}, .endpoints = before, .violations = {}, .area_um2 = area, .clock_paths = {}};
    const ClockEvalState reduced{.branches = {}, .endpoints = replay.window(), .violations = {}, .area_um2 = replay.area(), .clock_paths = {}};
    EXPECT_TRUE(final_recovery ? AcceptFinalAreaRecovery(original, reduced, fixture.environment.target_ns)
                               : AcceptAreaRecovery(original, reduced, before.latest(), fixture.environment.target_ns));
  }
}

TEST(UnifiedOpt, DownsizingPreservesTheIsoSlewBoundAtTheDriverAndReceiver)
{
  for (const auto objective : {Objective::kEarlyDownsize, Objective::kDownsize, Objective::kFinalDownsize, Objective::kSlewFundingDownsize}) {
    for (const std::string_view case_name : {"legal", "output_slew", "receiver_slew", "worsens_incumbent", "improves_incumbent", "pin_limit"}) {
      SCOPED_TRACE(static_cast<int>(objective));
      SCOPED_TRACE(case_name);
      TreeFixture fixture;
      fixture.environment.robust_slew_limit_ns = 0.14;
      fixture.environment.slew_limit_ns = 0.2;
      const double proposed_slew = case_name == "legal" || case_name == "receiver_slew" ? 0.12 : 0.16;
      for (auto& table : fixture.masters.front().liberty.timing_arc.slew_tables) {
        std::ranges::fill(table.values, proposed_slew);
      }
      const auto early = fixture.stage(0U, 23, 1U);
      const auto receiver = fixture.endpoint(early, 23);
      if (case_name == "receiver_slew") {
        fixture.nodes[receiver].signal.slew.fill(0.1);
      } else if (case_name == "worsens_incumbent" || case_name == "improves_incumbent" || case_name == "pin_limit") {
        const bool worsens = case_name == "worsens_incumbent";
        const double measured_slew = worsens ? 0.16 : 0.17;
        fixture.nodes[early].editDriver().output_slew.values.fill(measured_slew);
        fixture.nodes[receiver].signal.slew.fill(measured_slew);
        const double old_modeled_slew = worsens ? 0.15 : measured_slew;
        for (auto& table : fixture.masters[1].liberty.timing_arc.slew_tables) {
          std::ranges::fill(table.values, old_modeled_slew);
        }
        if (case_name == "pin_limit") {
          fixture.nodes[receiver].editInput().input_limit_ns = 0.15;
        }
      }
      fixture.endpoint(fixture.stage(0U, 43, 2U), 43, 0.01, 0.2);
      ClockTreeModel tree(fixture.environment, fixture.nodes);
      const auto area = tree.area();
      const bool accepted = case_name == "legal" || case_name == "improves_incumbent";
      EXPECT_EQ(tree.resize(early, fixture.masters.front(), objective), accepted);
      if (accepted) {
        EXPECT_LT(tree.area(), area);
        EXPECT_NEAR(tree.lateOutputSlew(early), proposed_slew, kTolerance);
      } else {
        EXPECT_DOUBLE_EQ(tree.area(), area);
        EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters[1].liberty);
      }
    }
  }
}

TEST(UnifiedOpt, SharedPaddingCanTradeLocalSpreadForLowerClockSkew)
{
  TreeFixture fixture(30.0, 0.00015);
  const auto branch = fixture.stage(0U, 3);
  const auto first = fixture.stage(branch, 403);
  const auto second = fixture.stage(branch, 803);
  fixture.endpoint(first, 403);
  fixture.endpoint(second, 803);
  const auto late = fixture.stage(0U, 63);
  fixture.endpoint(late, 63, 0.01, 0.30);

  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto before = tree.window();
  const auto before_branch = tree.window(branch);
  const std::array children{first, second};
  ASSERT_TRUE(tree.insert(branch, children, {203, 101}, Objective::kPadding, std::numeric_limits<double>::infinity()));
  EXPECT_GT(tree.window(branch).skew(), before_branch.skew());
  EXPECT_LT(tree.window().skew(), before.skew());
  EXPECT_EQ(tree.window().max, before.max);
}

TEST(UnifiedOpt, RegionalPaddingAtFixedParentIgnoresSubResolutionSlewChangeOnSibling)
{
  for (const auto pin_cap_delta : {0.00001, 0.001}) {
    SCOPED_TRACE(pin_cap_delta);
    TreeFixture fixture;
    fixture.environment.robust_slew_limit_ns = 0.14;
    auto& source = fixture.masters[3].liberty;
    for (auto& table : source.timing_arc.slew_tables) {
      table.values = {0.04, 0.14, 0.04, 0.14};
    }
    auto& sibling = fixture.masters[2].liberty;
    for (auto& table : sibling.timing_arc.slew_tables) {
      table.values = {0.25, 0.25, 0.30, 0.30};
    }
    fixture.nodes.front().editDriver().cell = &source;
    const auto regional = fixture.stage(0U, 23, 1U);
    fixture.nodes[regional].editInput().pin_cap_pf -= pin_cap_delta;
    fixture.nodes.front().editDriver().cap_pf -= pin_cap_delta;
    for (const auto x : {43, 63}) {
      const auto leaf = fixture.stage(regional, x);
      fixture.endpoint(leaf, x);
      fixture.nodes[leaf].reconnect = false;
    }
    const auto late = fixture.stage(0U, 83, 2U);
    const auto late_leaf = fixture.stage(late, 103);
    fixture.endpoint(late_leaf, 103, 0.01, 0.16);
    fixture.nodes[late].reconnect = false;
    fixture.nodes[late_leaf].reconnect = false;
    for (auto& node : fixture.nodes) {
      node.move = node.resize = false;
    }
    fixture.nodes[late].signal.slew.fill(0.05 - pin_cap_delta / 2.0);
    fixture.nodes[late].editDriver().output_slew.values.fill(0.25 + fixture.nodes[late].signal.slew[2] / 10.0);
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    const auto original = tree.window();
    const auto slew = tree.lateOutputSlew(late);
    const auto ceiling = tree.area() + fixture.masters.front().liberty.area_um2;
    ASSERT_GT(slew, fixture.environment.robust_slew_limit_ns);
    ASSERT_GT(original.skew(), fixture.environment.target_ns);

    BalanceClockSkew(tree, ceiling);

    EXPECT_EQ(tree.window().max, original.max);
    if (pin_cap_delta / 20.0 < kTimingEpsilonNs) {
      ASSERT_NE(tree.nodes()[regional].parent, 0U);
      const auto& pad = tree.nodes()[tree.nodes()[regional].parent];
      EXPECT_TRUE(pad.balancing);
      EXPECT_EQ(pad.driverData().children, std::vector{regional});
      EXPECT_EQ(pad.localWindow().leaf_stages, 2U);
      EXPECT_LT(tree.window().skew(), original.skew());
      EXPECT_GT(tree.lateOutputSlew(late), slew);
      EXPECT_LE(tree.lateOutputSlew(late) - slew, kTimingEpsilonNs);
    } else {
      EXPECT_EQ(tree.nodes()[regional].parent, 0U);
      EXPECT_DOUBLE_EQ(tree.window().skew(), original.skew());
      EXPECT_DOUBLE_EQ(tree.lateOutputSlew(late), slew);
    }
  }
}

TEST(UnifiedOpt, RejectsPaddingOneLeafWhenAnotherHoldsTheEarlyEdge)
{
  TreeFixture fixture;
  const auto tied = fixture.stage(0U);
  fixture.endpoint(tied);
  fixture.nodes[tied].reconnect = false;
  const auto candidate = fixture.stage(0U);
  fixture.endpoint(candidate);
  fixture.endpoint(candidate);
  const auto late = fixture.stage(0U);
  fixture.endpoint(late, 3, 0.01, 0.2);
  fixture.nodes[late].reconnect = false;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  const auto area = tree.area();
  ASSERT_EQ(tree.window(candidate).leaf_stages, 1U);
  ASSERT_GT(before.skew(), fixture.environment.target_ns);
  BalanceClockSkew(tree, std::numeric_limits<double>::infinity());
  EXPECT_EQ(tree.nodes()[candidate].parent, 0U);
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_DOUBLE_EQ(tree.area(), area);
  EXPECT_DOUBLE_EQ(tree.window().skew(), before.skew());
}

TEST(UnifiedOpt, DoesNotPadSharedSubtreeWhileAnUneditableBranchHoldsTheEarlyEdge)
{
  TreeFixture fixture;
  const auto earliest = fixture.stage(0U);
  fixture.endpoint(earliest, 3, 0.01, -0.1);
  fixture.nodes[earliest].reconnect = false;
  const auto shared = fixture.stage(0U);
  fixture.endpoint(fixture.stage(shared));
  fixture.endpoint(fixture.stage(shared));
  const auto late = fixture.stage(0U);
  fixture.endpoint(late, 3, 0.01, 0.3);
  fixture.nodes[late].reconnect = false;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  const auto area = tree.area();
  ASSERT_EQ(tree.window(shared).leaf_stages, 2U);
  ASSERT_GT(tree.window(shared).min[2], before.min[2]);
  ASSERT_LT(tree.window(shared).min[2], before.max[2] - fixture.environment.target_ns);
  BalanceClockSkew(tree, std::numeric_limits<double>::infinity());
  EXPECT_EQ(tree.nodes()[shared].parent, 0U);
  EXPECT_DOUBLE_EQ(tree.area(), area);
  EXPECT_DOUBLE_EQ(tree.window().skew(), before.skew());
}

TEST(UnifiedOpt, PaddingSkipsTheEarlyBranchWithCumulativeCouplingExposure)
{
  TreeFixture fixture;
  fixture.environment.min_stage_delay_ns = 0.05;
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.09, 0.29, 0.09, 0.29};
  }
  const auto trunk = fixture.stage(0U, 103);
  const auto exposed = fixture.stage(trunk, 203);
  const auto exposed_sink = fixture.endpoint(exposed);
  const auto safe = fixture.stage(0U, 23, 0U, 0.03);
  fixture.endpoint(safe, 23);
  fixture.masters[3].liberty.area_um2 = 40.0;
  const auto late = fixture.stage(0U, 43, 3U);
  fixture.endpoint(late, 43, 0.01, 0.31);
  fixture.nodes[trunk].reconnect = false;
  fixture.nodes[late].reconnect = false;
  fixture.nodes[exposed_sink].reconnect = false;
  for (const auto id : {trunk, exposed, safe, late}) {
    fixture.nodes[id].move = false;
  }

  constexpr double pad_area = 2.0;
  auto grounded_nodes = fixture.nodes;
  grounded_nodes[safe].reconnect = false;
  grounded_nodes[safe].signal.arrival.fill(0.13);
  ClockTreeModel grounded(fixture.environment, std::move(grounded_nodes));
  ASSERT_LT(grounded.window(exposed).latest(), grounded.window(safe).latest());
  BalanceClockSkew(grounded, grounded.area() + pad_area);
  EXPECT_TRUE(grounded.nodes()[grounded.nodes()[exposed].parent].balancing);

  fixture.nodes[trunk].editDriver().timing_cap_pf = 0.085;
  fixture.nodes[exposed].editDriver().timing_cap_pf = 0.085;
  ClockTreeModel coupled(fixture.environment, std::move(fixture.nodes));
  const auto branch = coupled.window(exposed);
  const auto clock = coupled.window();
  const auto projected = coupled.coupledTimingWindows();
  EXPECT_NEAR(projected.branch_windows[exposed].latest() - branch.latest(), 0.15, kTolerance);
  EXPECT_NEAR(projected.clock.latest(), clock.latest(), kTolerance);
  EXPECT_GE(projected.branch_windows[exposed].latest(), projected.clock.latest() - fixture.environment.min_stage_delay_ns);
  EXPECT_NEAR(projected.branch_windows[safe].latest(), coupled.window(safe).latest(), kTolerance);

  BalanceClockSkew(coupled, coupled.area() + pad_area);
  EXPECT_EQ(coupled.nodes()[exposed].parent, trunk);
  EXPECT_TRUE(coupled.nodes()[coupled.nodes()[safe].parent].balancing);
}

TEST(UnifiedOpt, PaddingDoesNotReapplyTheModeledMillerResponseOnSparseOrDensePaths)
{
  TreeFixture fixture;
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.09, 0.29, 0.09, 0.29};
  }
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 100;
  technology.layers.resize(1);
  technology.layers.front().horizontal = true;
  technology.layers.front().preferred_pitch_dbu = 20;
  technology.layers.front().edge_capacitance_pf_per_um = 0.01;
  const std::array signals{icts::ClockWireRect{0, 100, 100, 200}, icts::ClockWireRect{100, 100, 200, 200}, icts::ClockWireRect{100, 100, 200, 200}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 3200, 1600}, signals, technology);
  if (!occupancy) {
    FAIL() << "Expected nonempty spatial padding fixture";
  }
  const icts::ClockRouteSegmentRc rc{.dbu_per_um = 100, .coupling_layer = icts::DescribeClockWireCoupling(technology, 0), .metal_width_um = 0.1};
  const icts::RouteEstimator routing(rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  fixture.environment.routing = &routing;
  const auto sparse = fixture.stage(0U, 20);
  const auto dense = fixture.stage(0U, 120);
  for (const auto& [stage, sink_x] : {std::pair{sparse, 70}, std::pair{dense, 170}}) {
    fixture.endpoint(stage, sink_x);
    const std::array load{icts::ClockLoad{.access_geom = {.point = {sink_x, 101}}, .pin_cap_pf = 0.01}};
    const auto measured = routing.measure(fixture.nodes[stage].driverData().output, load);
    if (!measured) {
      FAIL() << "Spatial route is unavailable";
    }
    fixture.nodes[stage].editDriver().cap_pf = measured->physical_load_pf;
    fixture.nodes[stage].editDriver().timing_cap_pf = measured->timing_load_pf;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto sparse_response = tree.couplingResponse(sparse, fixture.masters.front().liberty);
  const auto dense_response = tree.couplingResponse(dense, fixture.masters.front().liberty);
  if (!sparse_response || !dense_response) {
    FAIL() << "Expected a coupling response in both regions";
  }
  EXPECT_GT(dense_response->delay_penalty_ns, sparse_response->delay_penalty_ns);
  EXPECT_GT(sparse_response->delay_penalty_ns, 0.0);
  const auto sparse_reserve = tree.routeLoadResponse(sparse, fixture.masters.front().liberty);
  const auto dense_reserve = tree.routeLoadResponse(dense, fixture.masters.front().liberty);
  if (!sparse_reserve || !dense_reserve) {
    FAIL() << "Expected a route load response in both regions";
  }
  EXPECT_GT(sparse_reserve->delay_penalty_ns, dense_reserve->delay_penalty_ns);
  EXPECT_NEAR(sparse_reserve->delay_penalty_ns + 2.0 * sparse_response->delay_penalty_ns,
              dense_reserve->delay_penalty_ns + 2.0 * dense_response->delay_penalty_ns, kTolerance);
  const auto projected = tree.coupledTimingWindows();
  const double sparse_late = tree.window(sparse).latest() + sparse_reserve->delay_penalty_ns;
  const double dense_late = tree.window(dense).latest() + dense_reserve->delay_penalty_ns;
  EXPECT_DOUBLE_EQ(projected.branch_windows[sparse].latest(), sparse_late);
  EXPECT_DOUBLE_EQ(projected.branch_windows[dense].latest(), dense_late);
  EXPECT_DOUBLE_EQ(projected.clock.latest(), std::max(sparse_late, dense_late));
  EXPECT_NEAR(projected.padding_limits[sparse].latest(), tree.window(dense).latest() - dense_response->delay_penalty_ns, kTolerance);
  EXPECT_NEAR(projected.padding_limits[dense].latest(), tree.window(sparse).latest() - sparse_response->delay_penalty_ns, kTolerance);
  EXPECT_GT(tree.independentRouteSkew(), tree.window().skew());

  TreeFixture shared;
  shared.environment.routing = &routing;
  shared.masters.front().liberty.timing_arc.delay_tables = fixture.masters.front().liberty.timing_arc.delay_tables;
  const auto fork = shared.stage(0U, 20);
  shared.endpoint(fork, 70);
  shared.endpoint(fork, 90);
  ClockTreeModel common(shared.environment, std::move(shared.nodes));
  EXPECT_NEAR(common.independentRouteSkew(), common.window().skew(), kTolerance);
}

TEST(UnifiedOpt, AreaRecoveryPreservesIndependentRouteMarginNearTheLateFrontier)
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 100;
  technology.layers.resize(1);
  auto& layer = technology.layers.front();
  layer.horizontal = true;
  layer.preferred_pitch_dbu = 20;
  layer.edge_capacitance_pf_per_um = 0.005;
  const std::array signals{icts::ClockWireRect{0, 100, 100, 200}};
  const auto map = icts::ClockWireOccupancyMap::build({0, 0, 3200, 1600}, signals, technology);
  if (!map) {
    FAIL() << "Missing spatial wire fixture";
  }
  const ClockRouteSegmentRc rc{.dbu_per_um = 100, .coupling_layer = icts::DescribeClockWireCoupling(technology, 0), .metal_width_um = 0.1};
  const icts::RouteEstimator routing(rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*map));
  for (const double slope : {0.0, 1.0}) {
    TreeFixture fixture;
    fixture.environment.routing = &routing;
    const auto driver = fixture.stage(0U, 23, 1U);
    const auto sink = fixture.endpoint(driver, 223);
    const auto peer = fixture.stage(0U, 45, 2U);
    fixture.endpoint(peer, 45, 0.01, 0.005);
    const std::array loads{icts::ClockLoad{.access_geom = {.point = fixture.nodes[sink].input}, .pin_cap_pf = fixture.nodes[sink].inputData().pin_cap_pf}};
    const auto route = routing.measure(fixture.nodes[driver].driverData().output, loads);
    if (!route) {
      FAIL() << "Missing stage route";
    }
    fixture.nodes[driver].editDriver().cap_pf = route->physical_load_pf;
    fixture.nodes[driver].editDriver().timing_cap_pf = route->timing_load_pf;
    // The two smaller-master models have identical delay at the measured load.
    const double unloaded = 0.06 - slope * route->timing_load_pf;
    for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
      table.values = {unloaded, unloaded + 0.2 * slope, unloaded, unloaded + 0.2 * slope};
    }
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    EXPECT_EQ(tree.resize(driver, fixture.masters.front(), Objective::kFinalDownsize), slope == 0.0);
  }
}

TEST(UnifiedOpt, PowerAreaRecoveryProtectsTrunkSlewAtProjectedLoad)
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 100;
  technology.layers.resize(1);
  auto& layer = technology.layers.front();
  layer.horizontal = true;
  layer.preferred_pitch_dbu = 20;
  layer.edge_capacitance_pf_per_um = 0.005;
  const std::array signals{icts::ClockWireRect{1500, 0, 2000, 500}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 3200, 1600}, signals, technology);
  ASSERT_TRUE(occupancy);
  const ClockRouteSegmentRc rc{.dbu_per_um = 100, .coupling_layer = icts::DescribeClockWireCoupling(technology, 0), .metal_width_um = 0.1};
  const icts::RouteEstimator routing(rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  fixture.environment.robust_slew_limit_ns = 0.10;
  fixture.environment.masters = std::span(fixture.masters).first(2U);
  const auto driver = fixture.stage(0U, 23, 1U);
  const auto child = fixture.stage(driver, 423, 1U);
  fixture.endpoint(child, 423);
  fixture.endpoint(fixture.stage(0U, 43, 1U), 43, 0.01, 0.20);
  for (auto& table : fixture.masters[0].liberty.timing_arc.delay_tables) {
    std::ranges::fill(table.values, 0.06);
  }
  for (auto& table : fixture.masters[0].liberty.timing_arc.slew_tables) {
    table.values = {0.05, 0.20, 0.05, 0.20};
  }
  ClockTreeModel nominal(fixture.environment, fixture.nodes);
  ASSERT_TRUE(nominal.resize(driver, fixture.masters[0], Objective::kFinalDownsize));
  EXPECT_LT(nominal.lateOutputSlew(driver), fixture.environment.robust_slew_limit_ns);
  fixture.environment.checkpoint = Checkpoint::kPowerAreaRecovery;
  ClockTreeModel projected(fixture.environment, fixture.nodes);
  const auto response = projected.routeLoadResponse(driver, fixture.masters[0].liberty);
  ASSERT_TRUE(response);
  ASSERT_GT(response->output_slew_ns, fixture.environment.robust_slew_limit_ns);
  EXPECT_FALSE(projected.resize(driver, fixture.masters[0], Objective::kFinalDownsize));
  EXPECT_EQ(projected.nodes()[driver].driverData().cell, &fixture.masters[1].liberty);
}

TEST(UnifiedOpt, SharedCouplingExposurePreservesPaddingHeadroom)
{
  TreeFixture fixture;
  fixture.environment.min_stage_delay_ns = 0.05;
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.09, 0.29, 0.09, 0.29};
  }
  const auto trunk = fixture.stage(0U, 103);
  const auto early = fixture.stage(trunk, 203);
  fixture.endpoint(fixture.stage(early, 303), 303);
  fixture.endpoint(fixture.stage(early, 323), 323);
  const auto late = fixture.stage(trunk, 403);
  fixture.endpoint(late, 403, 0.01, 0.23);
  fixture.nodes[trunk].editDriver().timing_cap_pf = 0.145;
  fixture.nodes[trunk].reconnect = false;
  fixture.nodes[late].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.move = false;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto nominal = tree.window();
  const auto projected = tree.coupledTimingWindows();
  const double earliest_branch_max = projected.branch_windows[early].latest();
  ASSERT_GE(earliest_branch_max, nominal.latest() - fixture.environment.min_stage_delay_ns);
  ASSERT_LT(earliest_branch_max, projected.clock.latest() - fixture.environment.min_stage_delay_ns);
  EXPECT_NEAR(projected.clock.latest() - nominal.latest(), earliest_branch_max - tree.window(early).latest(), kTolerance);

  BalanceClockSkew(tree, std::numeric_limits<double>::infinity());
  ASSERT_NE(tree.nodes()[early].parent, trunk);
  EXPECT_TRUE(tree.nodes()[tree.nodes()[early].parent].balancing);
  EXPECT_LT(tree.window().skew(), nominal.skew());
  EXPECT_NEAR(tree.window().latest(), nominal.latest(), kTolerance);
}

TEST(UnifiedOpt, SpatialPaddingKeepsTheOpposingSwitchPathWithinTheIndependentLateEdge)
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 100;
  technology.layers.resize(1);
  technology.layers.front().horizontal = true;
  technology.layers.front().preferred_pitch_dbu = 20;
  const std::array signal_bounds{icts::ClockWireRect{100, 100, 200, 200}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 400, 400}, signal_bounds, technology);
  if (!occupancy) {
    FAIL() << "Expected a spatial coupling map";
  }
  const icts::ClockRouteSegmentRc rc{.dbu_per_um = 100, .coupling_layer = icts::DescribeClockWireCoupling(technology, 0)};
  const icts::RouteEstimator routing(rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  for (const bool has_switching_window : {false, true}) {
    TreeFixture fixture;
    fixture.environment.routing = &routing;
    fixture.environment.min_stage_delay_ns = 0.05;
    for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
      table.values = {0.09, 0.29, 0.09, 0.29};
    }
    const auto early = fixture.stage(0U);
    fixture.endpoint(early);
    const auto late = fixture.stage(0U);
    const auto loaded = fixture.stage(late);
    fixture.endpoint(loaded, 3, 0.01, 0.04);
    for (const auto id : {late, loaded}) {
      fixture.nodes[id].reconnect = false;
      fixture.nodes[id].editDriver().cap_pf = 0.02;
      fixture.nodes[id].editDriver().timing_cap_pf = has_switching_window ? 0.07 : 0.02;
    }
    for (auto& node : fixture.nodes) {
      node.move = false;
    }
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    EXPECT_NEAR(tree.window().latest(), 0.24, kTolerance);
    BalanceClockSkew(tree, tree.area() + 2.0);
    EXPECT_EQ(tree.nodes()[tree.nodes()[early].parent].balancing, !has_switching_window);
  }
}

auto spatialPaddingRouting() -> icts::RouteEstimator
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 100;
  technology.layers.resize(1);
  auto& layer = technology.layers.front();
  layer.horizontal = true;
  layer.preferred_pitch_dbu = 20;
  layer.edge_capacitance_pf_per_um = 0.01;
  const std::array signals{icts::ClockWireRect{100, 100, 200, 200}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 3200, 1600}, signals, technology);
  const ClockRouteSegmentRc rc{.dbu_per_um = 100, .coupling_layer = icts::DescribeClockWireCoupling(technology, 0), .metal_width_um = 0.1};
  return icts::RouteEstimator(rc, {}, {}, occupancy ? std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy) : nullptr);
}

TEST(UnifiedOpt, DirtyPathArrivalsMatchColdWalksAcrossSharedAndIndependentRoutes)
{
  TreeFixture fixture(20.0, 0.0001);
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  const auto common = fixture.stage(0U, 23);
  const auto left = fixture.stage(common, 103, 1U);
  const auto right = fixture.stage(common, 203);
  const auto nested = fixture.stage(left, 123, 0U, 0.03);
  const auto launch = fixture.endpoint(nested, 183);
  const auto capture = fixture.endpoint(right, 303);
  for (const auto driver : {common, left, right, nested}) {
    fixture.nodes[driver].editDriver().route_load_reserve_pf = 0.01;
  }
  const ClockPathBudget path{.late = launch, .early = capture, .slack_at_zero_skew_ns = 0.1, .timing = {}};
  std::vector<ClockTreeModel::PathArrival> samples(fixture.nodes.size());
  for (const bool independent : {false, true}) {
    fixture.environment.independent_routes = independent;
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    tree.protectClockPaths(std::span(&path, 1U), fixture.environment.target_ns);
    const auto check = [&](std::span<const NodeId> changed) {
      tree.propagatePathArrivals(changed, samples);
      for (const auto id : changed) {
        const auto cold = tree.pathArrival(id);
        EXPECT_EQ(samples[id].depth, cold.depth);
        for (std::size_t edge = 0U; edge < cold.values.size(); ++edge) {
          EXPECT_NEAR(samples[id].values[edge], cold.values[edge], kTimingEpsilonNs);
        }
        for (std::size_t edge = 0U; edge < cold.route_delay.size(); ++edge) {
          EXPECT_NEAR(samples[id].route_delay[edge], cold.route_delay[edge], kTimingEpsilonNs);
        }
      }
    };
    const std::array forest{left, nested, launch, right, capture};
    samples[common].values.fill(1.0);
    samples[common].depth = 1U;
    check(forest);
    const std::array whole{NodeId{0}, common, right, capture, left, nested, launch};
    check(whole);
    if (independent) {
      EXPECT_GT(samples[launch].route_delay.front(), 0.0);
    }
  }
}

TEST(UnifiedOpt, CoupledAndExposedWindowsMatchColdPricingAcrossEditsAndRollback)
{
  const auto routing = spatialPaddingRouting();
  TreeFixture fixture(0.0, 0.0, 0.01);
  fixture.environment.routing = &routing;
  fixture.environment.cap_limit_pf = 0.5;
  fixture.environment.min_stage_delay_ns = 0.05;
  fixture.nodes.front().editDriver().cap_limit_pf = fixture.environment.cap_limit_pf;
  for (auto& master : fixture.masters) {
    master.liberty.output_cap_limit_pf = fixture.environment.cap_limit_pf;
  }
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.09, 0.29, 0.09, 0.29};
  }
  const auto first = fixture.stage(0U, 23);
  fixture.endpoint(first, 23);
  const auto second = fixture.stage(0U, 203);
  fixture.endpoint(second, 403);
  fixture.endpoint(fixture.stage(0U, 423, 1U), 423, 0.01, 0.4);
  const std::array group{first, second};
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto compare = [](const TimingWindow& cached, const TimingWindow& cold) {
    EXPECT_EQ(cached.min, cold.min);
    EXPECT_EQ(cached.max, cold.max);
    EXPECT_EQ(cached.valid, cold.valid);
    EXPECT_EQ(cached.endpoints, cold.endpoints);
    EXPECT_EQ(cached.leaf_stages, cold.leaf_stages);
    EXPECT_EQ(cached.late_arrival_sum, cold.late_arrival_sum);
    EXPECT_EQ(cached.late_samples, cold.late_samples);
    EXPECT_EQ(cached.generated_depth, cold.generated_depth);
  };
  const auto check = [&] {
    ClockTreeModel cold(fixture.environment, tree.nodes());
    const auto& cached = tree.coupledTimingWindows();
    const auto& expected = cold.coupledTimingWindows();
    EXPECT_EQ(&cached, &tree.coupledTimingWindows());
    compare(cached.clock, expected.clock);
    ASSERT_EQ(cached.branch_windows.size(), tree.nodes().size());
    ASSERT_EQ(cached.padding_limits.size(), tree.nodes().size());
    for (NodeId id = 0U; id < tree.nodes().size(); ++id) {
      compare(cached.branch_windows[id], expected.branch_windows[id]);
      compare(cached.padding_limits[id], expected.padding_limits[id]);
      compare(tree.routeExposedSubtree(id), cold.routeExposedSubtree(id));
    }
  };
  check();
  const auto ceiling = tree.area() + fixture.masters.front().liberty.area_um2;
  tree.beginPaddingJournal();
  ASSERT_TRUE(tree.insert(0U, group, {23, 101}, Objective::kPadding, ceiling));
  check();
  tree.finishPaddingJournal(false);
  ASSERT_EQ(tree.edits(), 0U);
  check();
  ASSERT_TRUE(tree.insert(0U, group, {203, 101}, Objective::kPadding, ceiling));
  check();
}

TEST(UnifiedOpt, SpatialPaddingRejectsUncommonRouteReserveOverflow)
{
  const auto routing = spatialPaddingRouting();
  ASSERT_TRUE(routing.hasSpatialCoupling());
  TreeFixture fixture(0.0, 0.0, 0.01);
  fixture.environment.routing = &routing;
  // This fixture measures timing sensitivity after full-track certification.
  fixture.environment.cap_limit_pf = 0.5;
  fixture.nodes.front().editDriver().cap_limit_pf = fixture.environment.cap_limit_pf;
  for (auto& master : fixture.masters) {
    master.liberty.output_cap_limit_pf = fixture.environment.cap_limit_pf;
  }
  fixture.environment.min_stage_delay_ns = 0.05;
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.09, 0.29, 0.09, 0.29};
  }
  const auto safe = fixture.stage(0U, 23);
  fixture.endpoint(safe, 23);
  const auto exposed = fixture.stage(0U, 203);
  fixture.endpoint(exposed, 403);
  const auto late = fixture.stage(0U, 423, 1U);
  const auto reference = fixture.endpoint(late, 423, 0.01, 0.4);
  fixture.nodes[late].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.move = node.resize = false;
  }

  const std::array group{safe, exposed};
  const Point<int> anchor{23, 101};
  ClockTreeModel witness(fixture.environment, fixture.nodes);
  const double area_ceiling = witness.area() + fixture.masters.front().liberty.area_um2;
  ASSERT_TRUE(witness.insert(0U, group, anchor, Objective::kPadding, area_ceiling));
  const auto padded = witness.coupledTimingWindows();
  const double nominal_late = std::max(witness.window(safe).latest(), witness.window(exposed).latest());
  const double safe_late = std::max(nominal_late, padded.branch_windows[safe].latest());
  const double exposed_late = padded.branch_windows[exposed].latest();
  ASSERT_LT(safe_late, exposed_late);
  fixture.nodes[reference].signal = signal(std::midpoint(safe_late, exposed_late));

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.coupledTimingWindows();
  ASSERT_LT(nominal_late, before.padding_limits[exposed].latest());
  ASSERT_LT(before.padding_limits[exposed].latest(), exposed_late);
  ASSERT_LT(before.branch_windows[exposed].latest() + fixture.environment.min_stage_delay_ns, before.padding_limits[exposed].latest());
  std::vector<NodeId> late_overflow;
  EXPECT_FALSE(tree.insert(0U, group, anchor, Objective::kPadding, area_ceiling, before.padding_limits, &late_overflow));
  EXPECT_EQ(late_overflow, (std::vector{exposed}));
  BalanceClockSkew(tree, area_ceiling);
  EXPECT_EQ(tree.nodes()[exposed].parent, 0U);
}

TEST(UnifiedOpt, SpatialPaddingCancelsSharedRouteReserveAboveTheFork)
{
  const auto routing = spatialPaddingRouting();
  ASSERT_TRUE(routing.hasSpatialCoupling());
  TreeFixture fixture(0.0, 0.0, 0.01);
  fixture.environment.routing = &routing;
  fixture.environment.min_stage_delay_ns = 0.05;
  for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
    table.values = {0.09, 0.29, 0.09, 0.29};
  }
  const auto trunk = fixture.stage(0U, 23);
  const auto fork = fixture.stage(trunk, 1223, 1U);
  const auto early = fixture.stage(fork, 1243);
  fixture.endpoint(early, 1243);
  const auto late = fixture.stage(fork, 1263, 1U);
  fixture.endpoint(late, 1263, 0.01, 0.16);
  fixture.nodes[late].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.move = node.resize = false;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.coupledTimingWindows();
  const auto shared = tree.routeLoadResponse(trunk, fixture.masters.front().liberty);
  ASSERT_TRUE(shared);
  ASSERT_GT(shared->delay_penalty_ns, 0.0);
  EXPECT_NEAR(before.branch_windows[early].latest() - tree.window(early).latest(), shared->delay_penalty_ns, kTolerance);
  EXPECT_NEAR(before.padding_limits[early].latest() - tree.window(late).latest(), shared->delay_penalty_ns, kTolerance);
  const auto area_ceiling = tree.area() + fixture.masters.front().liberty.area_um2;
  BalanceClockSkew(tree, area_ceiling);
  const auto pad = tree.nodes()[early].parent;
  ASSERT_NE(pad, fork);
  EXPECT_TRUE(tree.nodes()[pad].balancing);
  const auto after = tree.coupledTimingWindows();
  EXPECT_LE(after.branch_windows[early].latest(), before.padding_limits[early].latest());
}

TEST(UnifiedOpt, AddsSharedStagesUntilTimingOrAreaRunsOut)
{
  TreeFixture fixture;
  const auto early = fixture.stage(0U, 403);
  const auto first = fixture.endpoint(fixture.stage(early, 423), 423);
  const auto second = fixture.endpoint(fixture.stage(early, 443), 443);
  fixture.masters[3].liberty.area_um2 = 30.0;
  const auto late = fixture.stage(0U, 83, 3U);
  fixture.endpoint(late, 83, 0.01, 0.74);
  fixture.nodes[late].reconnect = false;
  fixture.environment.min_stage_delay_ns = 0.05;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto area = tree.area();
  BalanceClockSkew(tree, area + 20.0);
  BalanceClockSkew(tree, area + 20.0);
  for (const auto endpoint : {first, second}) {
    std::size_t shared = 0;
    for (auto parent = tree.nodes()[endpoint].parent; parent != 0U; parent = tree.nodes()[parent].parent) {
      if (tree.nodes()[parent].balancing) {
        EXPECT_EQ(tree.nodes()[parent].localWindow().endpoints, 2U);
        ++shared;
      }
    }
    EXPECT_GT(shared, 3U);
  }
  EXPECT_LE(tree.area(), area + 20.0);
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns);
}

TEST(UnifiedOpt, SharedPaddingCanExtendTheDeepestEarlyPath)
{
  TreeFixture fixture;
  fixture.environment.slew_limit_ns = 0.2;
  fixture.environment.robust_slew_limit_ns = 0.142892;
  for (auto& table : fixture.masters.front().liberty.timing_arc.slew_tables) {
    std::ranges::fill(table.values, 0.16);
  }
  const auto early = fixture.stage(0U, 23, 1U);
  const auto first = fixture.endpoint(fixture.stage(early, 43, 1U), 43);
  const auto second = fixture.endpoint(fixture.stage(early, 63, 1U), 63);
  const auto late = fixture.stage(0U, 83, 1U);
  const auto last = fixture.endpoint(fixture.stage(late, 103, 1U), 103, 0.01, 0.12);
  for (auto& node : fixture.nodes) {
    node.move = false;
    node.editInput().input_limit_ns = node.editDriver().output_limit_ns = fixture.environment.slew_limit_ns;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto original_depth = tree.depth(last);
  const auto before = tree.window();
  ASSERT_EQ(tree.depth(first), original_depth);
  ASSERT_EQ(tree.depth(second), original_depth);
  ASSERT_EQ(tree.depth(last), original_depth);
  ASSERT_GT(before.skew(), fixture.environment.target_ns);

  BalanceClockSkew(tree, std::numeric_limits<double>::infinity());

  const auto pad = tree.nodes()[early].parent;
  ASSERT_TRUE(tree.nodes()[pad].balancing);
  EXPECT_EQ(tree.window(pad).endpoints, 2U);
  EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_LE(tree.lateOutputSlew(pad), fixture.environment.robust_slew_limit_ns);
  EXPECT_LE(tree.lateOutputSlew(early), fixture.environment.slew_limit_ns);
  EXPECT_EQ(tree.depth(first), original_depth + 1U);
  EXPECT_EQ(tree.depth(second), original_depth + 1U);
  EXPECT_EQ(tree.depth(last), original_depth);
  EXPECT_DOUBLE_EQ(tree.window().latest(), before.latest());
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns);
}

TEST(UnifiedOpt, RejectsThePadSiteWhenItsMinimumAreaLegalMasterExhaustsLateSlack)
{
  for (const bool same_area : {false, true}) {
    TreeFixture fixture(0.0, 0.0, 0.08);
    if (same_area) {
      fixture.masters[1].liberty.area_um2 = fixture.masters.front().liberty.area_um2;
    }
    fixture.environment.min_stage_delay_ns = 0.03;
    const auto early = fixture.stage(0U);
    fixture.endpoint(fixture.stage(early), 3, 0.01, -0.1);
    fixture.endpoint(fixture.stage(early));
    const auto late = fixture.stage(0U);
    fixture.endpoint(late, 3, 0.01, 0.17);
    fixture.nodes[late].reconnect = false;
    for (auto& node : fixture.nodes) {
      node.move = false;
    }
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto before = tree.window();
    const auto area = tree.area();
    const auto headroom = before.latest() - tree.window(early).latest();
    ASSERT_LT(headroom, fixture.environment.target_ns);
    ASSERT_GT(headroom, 0.06);
    EXPECT_EQ(tree.insert(0U, std::span(&early, 1U), {3, 101}, Objective::kPadding, area + 3.0), same_area);
    EXPECT_NEAR(tree.area(), area + (same_area ? fixture.masters.front().liberty.area_um2 : 0.0), kTolerance);
  }
}

TEST(UnifiedOpt, PaddingUsesTheMinimumAreaMasterWithinRobustSlew)
{
  for (const auto weak_slew : {0.05, 0.25}) {
    TreeFixture fixture;
    fixture.environment.robust_slew_limit_ns = 0.15;
    for (auto& table : fixture.masters.front().liberty.timing_arc.slew_tables) {
      table.values.assign(4U, weak_slew);
    }
    const auto early = fixture.stage(0U, 3, 1U);
    fixture.endpoint(early);
    fixture.masters[3].liberty.area_um2 = 30.0;
    const auto late = fixture.stage(0U, 3, 3U);
    fixture.endpoint(late, 3, 0.01, 0.2);
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    if (weak_slew > fixture.environment.robust_slew_limit_ns) {
      EXPECT_FALSE(tree.insert(0U, std::span(&early, 1U), {3, 101}, Objective::kPadding, tree.area() + 2.0));
    }
    ASSERT_TRUE(tree.insert(0U, std::span(&early, 1U), {3, 101}, Objective::kPadding, tree.area() + 3.0));
    const auto& pad = tree.nodes()[tree.nodes()[early].parent];
    EXPECT_EQ(pad.driverData().cell->cell_master, weak_slew > fixture.environment.robust_slew_limit_ns ? "strong" : "weak");
    EXPECT_LE(pad.driverData().output_slew.values[2], fixture.environment.robust_slew_limit_ns);
  }
}

TEST(UnifiedOpt, SharedPaddingTriesAQualifiedMasterBelowTheCostOfSplitting)
{
  TreeFixture fixture;
  fixture.environment.min_stage_delay_ns = 0.03;
  const std::array early{fixture.stage(0U, 23), fixture.stage(0U, 43)};
  for (const auto child : early) {
    fixture.endpoint(fixture.stage(child, 63 + 40 * static_cast<int>(child)), 3, 0.01, -0.10);
    fixture.endpoint(fixture.stage(child, 83 + 40 * static_cast<int>(child)));
  }
  const auto late = fixture.stage(0U, 63);
  fixture.endpoint(late, 3, 0.01, 0.17);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto area = tree.area();
  const auto split_area = 2.0 * fixture.masters.front().liberty.area_um2;
  EXPECT_FALSE(tree.insert(0U, std::span(early).first(1), {3, 101}, Objective::kPadding, area + split_area));
  ASSERT_TRUE(tree.insert(0U, early, {3, 101}, Objective::kPadding, area + split_area));
  const auto pad = tree.nodes()[early.front()].parent;
  EXPECT_EQ(pad, tree.nodes()[early.back()].parent);
  EXPECT_EQ(tree.nodes()[pad].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_LT(tree.area() - area, split_area);
}

TEST(UnifiedOpt, PrunesTheLateSlackOverflowBeforeSplittingSharedPadding)
{
  TreeFixture fixture(0.0, 0.0, 0.08);
  fixture.environment.min_stage_delay_ns = 0.03;
  const auto left = fixture.stage(0U, 3);
  fixture.endpoint(left, 3);
  const auto overflow = fixture.stage(0U, 43);
  fixture.endpoint(overflow, 43, 0.01, 0.01);
  fixture.endpoint(overflow, 43, 0.01, 0.11);
  const auto right = fixture.stage(0U, 83);
  fixture.endpoint(right, 83);
  // Keep the small skew gain from retaining the overflow branch economic.
  fixture.masters[3].liberty.area_um2 = 100.0;
  const auto late = fixture.stage(0U, 123, 3U);
  fixture.endpoint(late, 123, 0.01, 0.19);
  fixture.nodes[late].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.move = false;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto budget = tree.area() + 4.0;
  const auto limits = tree.coupledTimingWindows();
  const std::array group{left, overflow, right};
  std::vector<NodeId> late_overflow;
  EXPECT_FALSE(tree.insert(0U, group, {3, 101}, Objective::kPadding, budget, limits.padding_limits, &late_overflow));
  EXPECT_EQ(late_overflow, (std::vector{overflow}));

  BalanceClockSkew(tree, budget);

  const auto pad = tree.nodes()[left].parent;
  ASSERT_NE(pad, 0U);
  EXPECT_EQ(tree.nodes()[pad].driverData().children, (std::vector{left, right}));
  EXPECT_EQ(tree.nodes()[overflow].parent, 0U);
}

TEST(UnifiedOpt, SplitsOverCapEarlyGroupIntoCompactSharedSubgroups)
{
  TreeFixture fixture(0.0, 0.0001);
  for (auto& master : fixture.masters) {
    master.liberty.output_cap_limit_pf = 0.03;
  }
  std::array<NodeId, 4> early{};
  constexpr std::array locations{403, 423, 4803, 4823};
  for (std::size_t index = 0; index < early.size(); ++index) {
    early.at(index) = fixture.stage(0U, locations.at(index));
    fixture.endpoint(early.at(index), locations.at(index));
  }
  fixture.masters[3].liberty.area_um2 = 10.0;
  const auto late = fixture.stage(0U, 3, 3U);
  fixture.endpoint(late, 3, 0.01, 0.18);
  fixture.nodes[late].reconnect = false;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto area = tree.area();
  std::vector<NodeId> late_overflow;
  EXPECT_FALSE(tree.insert(0U, early, {203, 101}, Objective::kPadding, area + 10.0, {}, &late_overflow));
  EXPECT_TRUE(late_overflow.empty());
  BalanceClockSkew(tree, area + 4.0);
  const auto left = tree.nodes()[early.front()].parent;
  const auto right = tree.nodes()[early.back()].parent;
  ASSERT_NE(left, 0U);
  ASSERT_NE(right, 0U);
  EXPECT_NE(left, right);
  EXPECT_EQ(tree.nodes()[left].driverData().children, (std::vector<NodeId>{early.at(0), early.at(1)}));
  EXPECT_EQ(tree.nodes()[right].driverData().children, (std::vector<NodeId>{early.at(2), early.at(3)}));
  EXPECT_LE(tree.nodes()[left].driverData().cap_pf, tree.nodes()[left].driverData().cap_limit_pf);
  EXPECT_LE(tree.nodes()[right].driverData().cap_pf, tree.nodes()[right].driverData().cap_limit_pf);
  EXPECT_NEAR(tree.area(), area + 4.0, kTolerance);
}

TEST(UnifiedOpt, RetainsSkewImprovementWithinBudgetEvenWhenFigureOfMeritIncreases)
{
  TreeFixture fixture;
  fixture.environment.min_stage_delay_ns = 0.02;
  fixture.nodes.front().signal = signal(1.0);
  const std::array group{fixture.stage(0U, 3), fixture.stage(0U, 43)};
  fixture.endpoint(group[0], 3);
  fixture.endpoint(group[1], 43);
  const auto late = fixture.stage(0U, 83);
  fixture.endpoint(late, 83, 0.01, 0.151);
  fixture.nodes[late].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.move = false;
  }
  const auto fom = [](const ClockTreeModel& tree) -> double {
    const auto window = tree.window();
    return (window.latest() + window.skew()) * tree.area();
  };
  fixture.environment.target_ns = 0.01;
  ClockTreeModel capped(fixture.environment, fixture.nodes);
  ClockTreeModel uncapped = capped;
  const auto before = fom(uncapped);
  const auto budget = capped.area() + fixture.masters.front().liberty.area_um2;
  const auto infinite = std::numeric_limits<double>::infinity();
  BalanceClockSkew(capped, budget);
  BalanceClockSkew(uncapped, infinite);
  EXPECT_EQ(capped.edits(), 1U);
  EXPECT_LE(capped.area(), budget);
  EXPECT_GT(fom(capped), before);
  EXPECT_DOUBLE_EQ(capped.window().latest(), uncapped.window().latest());
  EXPECT_DOUBLE_EQ(capped.window().skew(), uncapped.window().skew());
  EXPECT_EQ(uncapped.edits(), 1U);

  fixture.environment.target_ns = 0.06;
  ClockTreeModel reachable(fixture.environment, std::move(fixture.nodes));
  auto trial = reachable;
  ASSERT_TRUE(trial.insert(0U, group, {23, 101}, Objective::kPadding, infinite));
  EXPECT_LE(trial.window().skew(), fixture.environment.target_ns);
  EXPECT_GT(fom(trial), before);
  BalanceClockSkew(reachable, infinite);
  EXPECT_EQ(reachable.edits(), 1U);
  EXPECT_LE(reachable.window().skew(), fixture.environment.target_ns);
  EXPECT_DOUBLE_EQ(reachable.window().latest(), trial.window().latest());
  EXPECT_GT(fom(reachable), before);
}

TEST(UnifiedOpt, KeepsBothSkewReducingPadsWithinTheAreaCeiling)
{
  TreeFixture fixture(0.0, 0.0, 0.39);
  fixture.environment.min_stage_delay_ns = 0.05;
  fixture.masters[3].liberty.area_um2 = 35.0;
  const auto early = fixture.stage(0U, 403);
  for (const int x : {423, 443}) {
    const auto child = fixture.stage(early, x);
    fixture.endpoint(child, x);
    fixture.nodes[child].reconnect = false;
  }
  const auto middle = fixture.stage(0U, 83);
  fixture.endpoint(middle, 83, 0.01, 0.22);
  const auto late = fixture.stage(0U, 123, 3U);
  fixture.endpoint(late, 123, 0.01, 0.64);
  fixture.nodes[middle].reconnect = fixture.nodes[late].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.move = node.resize = false;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto fom = [](const ClockTreeModel& trial) -> double { return (trial.window().latest() + trial.window().skew()) * trial.area(); };
  const auto area_limit = std::numeric_limits<double>::infinity();
  auto trial = tree;
  ASSERT_TRUE(trial.insert(0U, std::span(&early, 1U), {203, 101}, Objective::kPadding, area_limit));
  const auto first_pad = trial.nodes()[early].parent;
  const auto one_pad_fom = fom(trial);
  EXPECT_LT(one_pad_fom, fom(tree));
  EXPECT_GT(trial.window().skew(), fixture.environment.target_ns);
  ASSERT_TRUE(trial.insert(0U, std::span(&first_pad, 1U), {103, 101}, Objective::kPadding, area_limit));
  EXPECT_LE(trial.window().skew(), fixture.environment.target_ns);
  EXPECT_GT(fom(trial), one_pad_fom);

  BalanceClockSkew(tree, area_limit);

  EXPECT_EQ(tree.edits(), 2U);
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns);
  EXPECT_DOUBLE_EQ(tree.window().latest(), trial.window().latest());
  EXPECT_NEAR(tree.area(), trial.area(), kTolerance);
}

TEST(UnifiedOpt, SingleLeafPaddingRespectsTheSameBudgetAtEitherSourceLatency)
{
  for (const double start : {0.0, 1.0}) {
    SCOPED_TRACE(start);
    TreeFixture fixture;
    fixture.nodes.front().signal = signal(start);
    fixture.masters[3].liberty.area_um2 = 15.0;
    const auto early = fixture.stage(0U, 43);
    fixture.endpoint(early, 43);
    const auto late = fixture.stage(0U, 83, 3U);
    fixture.endpoint(late, 83, 0.01, 0.30);
    fixture.nodes[late].reconnect = false;
    for (auto& node : fixture.nodes) {
      node.move = node.resize = false;
    }
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto fom = [](const ClockTreeModel& candidate) -> double { return (candidate.window().latest() + candidate.window().skew()) * candidate.area(); };
    const auto before_fom = fom(tree);
    const auto area_limit = tree.area() + fixture.masters.front().liberty.area_um2;
    auto trial = tree;
    ASSERT_EQ(tree.window(early).leaf_stages, 1U);
    ASSERT_TRUE(trial.insert(0U, std::span(&early, 1U), {23, 101}, Objective::kPadding, area_limit));
    const auto pad_fom = fom(trial);
    const bool improves_fom = pad_fom < before_fom;
    ASSERT_EQ(improves_fom, start == 0.0);

    BalanceClockSkew(tree, area_limit);

    EXPECT_EQ(tree.edits(), 1U);
    EXPECT_NEAR(tree.area(), area_limit, kTolerance);
    EXPECT_NEAR(tree.window().skew(), trial.window().skew(), kTolerance);
    EXPECT_NEAR(tree.window().latest(), trial.window().latest(), kTolerance);
  }
}

TEST(UnifiedOpt, SingleLeafPaddingUnlocksBeneficialSharedPadding)
{
  TreeFixture fixture(0.0, 0.0, 0.145);
  fixture.masters[3].liberty.area_um2 = 35.0;
  const auto isolated = fixture.stage(0U, 403);
  fixture.endpoint(isolated, 403, 0.01, 0.20);
  const auto carrier = fixture.stage(0U, 83);
  const auto shared = fixture.stage(carrier, 123);
  for (const int x : {143, 163}) {
    const auto leaf = fixture.stage(shared, x);
    fixture.endpoint(leaf, x, 0.01, 0.01);
    fixture.nodes[leaf].reconnect = false;
  }
  const auto late = fixture.stage(0U, 203, 3U);
  fixture.endpoint(late, 203, 0.01, 0.49);
  fixture.nodes[carrier].reconnect = fixture.nodes[late].reconnect = false;
  for (auto& node : fixture.nodes) {
    node.move = node.resize = false;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto fom = [](const ClockTreeModel& candidate) -> double { return (candidate.window().latest() + candidate.window().skew()) * candidate.area(); };
  const auto area_limit = std::numeric_limits<double>::infinity();
  ASSERT_EQ(tree.window(isolated).leaf_stages, 1U);
  ASSERT_EQ(tree.window(shared).leaf_stages, 2U);
  ASSERT_LT(tree.window(isolated).min[2], tree.window(shared).min[2]);
  auto trial = tree;
  ASSERT_TRUE(trial.insert(0U, std::span(&isolated, 1U), {203, 101}, Objective::kPadding, area_limit));
  const auto isolated_pad = trial.nodes()[isolated].parent;
  ASSERT_DOUBLE_EQ(trial.window().min[2], trial.window(shared).min[2]);
  ASSERT_GT(fom(trial), fom(tree));
  ASSERT_TRUE(trial.insert(carrier, std::span(&shared, 1U), {103, 101}, Objective::kPadding, area_limit));
  const auto retained_fom = fom(trial);
  ASSERT_LT(retained_fom, fom(tree));
  ASSERT_GT(trial.window().skew(), fixture.environment.target_ns);
  ASSERT_TRUE(trial.insert(0U, std::span(&isolated_pad, 1U), {103, 101}, Objective::kPadding, area_limit));
  ASSERT_LE(trial.window().skew(), fixture.environment.target_ns);
  ASSERT_GT(fom(trial), retained_fom);

  BalanceClockSkew(tree, area_limit);

  EXPECT_EQ(tree.edits(), 3U);
  EXPECT_TRUE(tree.nodes()[tree.nodes()[isolated].parent].balancing);
  EXPECT_TRUE(tree.nodes()[tree.nodes()[shared].parent].balancing);
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns);
  EXPECT_DOUBLE_EQ(tree.window().latest(), trial.window().latest());
  EXPECT_NEAR(tree.area(), trial.area(), kTolerance);
}

TEST(UnifiedOpt, PaddingRejectsAnchorsThatSnapToTheParentOrigin)
{
  for (const int receiver : {23, 43}) {
    SCOPED_TRACE(receiver);
    TreeFixture fixture;
    fixture.environment.target_ns = 0.12;
    fixture.masters[3].liberty.area_um2 = 30.0;
    if (receiver == 23) {
      auto single_site = placement();
      single_site.rows.front().origin = {20, 100};
      single_site.rows.front().count_x = 1;
      fixture.environment.placement = LocalLegalization::prepareCellEnvironment(single_site);
    }
    const auto parent = fixture.stage(0U, 23);
    fixture.nodes[parent].balancing = true;
    fixture.nodes[parent].reconnect = false;
    const std::array children{fixture.stage(parent, receiver), fixture.stage(parent, receiver)};
    for (const auto child : children) {
      fixture.endpoint(child, receiver);
    }
    const auto late = fixture.stage(0U, 83, 3U);
    fixture.endpoint(late, 83, 0.01, 0.32);
    fixture.nodes[late].reconnect = false;
    for (auto& node : fixture.nodes) {
      node.move = node.resize = false;
    }
    const auto size = fixture.nodes.size();
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto parent_pose = tree.nodes()[parent].driverData().placement;
    if (!parent_pose) {
      FAIL() << "Expected a placed parent";
    }
    if (receiver == 23) {
      auto coincident = tree;
      // Establish the geometric snap independently. With physical
      // reservations the editor must now refuse this occupied site.
      const auto snap
          = LocalLegalization::planCellAnchors({.cells = {{.name = "pad", .desired_output = {receiver, 101}, .geometry = fixture.masters.front().geometry}},
                                                .prepared_environment = fixture.environment.placement});
      ASSERT_TRUE(snap.success);
      EXPECT_EQ(snap.placements.front().origin, parent_pose->origin);
      ASSERT_FALSE(coincident.insert(parent, children, {receiver, 101}, Objective::kPadding, std::numeric_limits<double>::infinity()));
      EXPECT_EQ(coincident.nodes().size(), size);
      EXPECT_EQ(coincident.edits(), 0U);
    }
    BalanceClockSkew(tree, std::numeric_limits<double>::infinity());
    if (receiver == 23) {
      EXPECT_EQ(tree.nodes().size(), size);
    } else {
      ASSERT_EQ(tree.nodes().size(), size + 1U);
      const auto& pad = tree.nodes().back();
      EXPECT_TRUE(pad.balancing);
      EXPECT_EQ(pad.parent, parent);
      if (!pad.driverData().placement) {
        FAIL() << "Expected a placed pad";
      }
      EXPECT_NE(pad.driverData().placement->origin, parent_pose->origin);
      EXPECT_NE(pad.input, tree.nodes()[parent].driverData().output);
    }
  }
}

TEST(UnifiedOpt, PadsWorstSingleLeafDeficitBeforeShallowerSharedSubtree)
{
  for (const bool room_for_shared : {false, true}) {
    TreeFixture fixture;
    const auto shared = fixture.stage(0U);
    fixture.endpoint(fixture.stage(shared));
    fixture.endpoint(fixture.stage(shared));
    const auto mixed = fixture.stage(0U);
    const auto outlier = fixture.stage(mixed, 43);
    fixture.masters[3].liberty.area_um2 = 60.0;
    const auto late = fixture.stage(mixed, 83, 3U);
    fixture.endpoint(outlier, 43, 0.01, -0.02);
    fixture.endpoint(late, 83, 0.01, 0.20);
    fixture.nodes[mixed].move = fixture.nodes[late].reconnect = false;
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto area = tree.area();
    const double budget = area + (room_for_shared ? 4.0 : 2.0);
    const auto before = tree.window().skew();
    BalanceClockSkew(tree, budget);
    ASSERT_NE(tree.nodes()[outlier].parent, mixed);
    EXPECT_TRUE(tree.nodes()[tree.nodes()[outlier].parent].balancing);
    EXPECT_LT(tree.window().skew(), before);
    if (room_for_shared) {
      ASSERT_NE(tree.nodes()[shared].parent, 0U);
      EXPECT_TRUE(tree.nodes()[tree.nodes()[shared].parent].balancing);
    } else {
      EXPECT_EQ(tree.nodes()[shared].parent, 0U);
    }
    EXPECT_NEAR(tree.area(), budget, kTolerance);
  }
}

TEST(UnifiedOpt, CoalescesSiblingBalancingStages)
{
  TreeFixture fixture;
  const auto pad_a = fixture.stage(0U);
  const auto pad_b = fixture.stage(0U, 23);
  const auto leaf_a = fixture.stage(pad_a, 43);
  const auto leaf_b = fixture.stage(pad_b, 63);
  fixture.endpoint(leaf_a);
  fixture.endpoint(leaf_b);
  fixture.nodes[pad_a].balancing = fixture.nodes[pad_b].balancing = true;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  RefineClockTree(tree);
  EXPECT_FALSE(tree.nodes()[pad_b].active);
  EXPECT_EQ(tree.nodes()[pad_a].driverData().children.size(), 2U);
  EXPECT_NEAR(tree.window().latest(), before.latest(), kTolerance);
  EXPECT_NEAR(tree.window().skew(), before.skew(), kTolerance);
}

TEST(UnifiedOpt, PolishCoalescesTheNearestPadsWithAStrongerKeeper)
{
  TreeFixture fixture;
  for (auto& table : fixture.masters[1].liberty.timing_arc.delay_tables) {
    table.values.assign(table.values.size(), 0.1);
  }
  fixture.masters[0].liberty.output_cap_limit_pf = 0.015;
  for (auto& master : std::span(fixture.masters).subspan(1)) {
    master.liberty.output_cap_limit_pf = 0.025;
  }
  const auto far = fixture.stage(0U, 3);
  const auto keeper = fixture.stage(0U, 103);
  const auto donor = fixture.stage(0U, 123);
  for (const auto pad : {far, keeper, donor}) {
    fixture.nodes[pad].balancing = true;
    const auto x = fixture.nodes[pad].driverData().output.get_x();
    fixture.endpoint(fixture.stage(pad, x), x);
  }
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.captureEdits();
  const auto area = tree.area();

  RefineClockTree(tree);

  EXPECT_TRUE(tree.nodes()[far].active);
  EXPECT_TRUE(tree.nodes()[keeper].active);
  EXPECT_FALSE(tree.nodes()[donor].active);
  EXPECT_EQ(tree.nodes()[keeper].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_NEAR(area - tree.area(), 2.0 * fixture.masters[0].liberty.area_um2 - fixture.masters[1].liberty.area_um2, kTolerance);
  const auto saved_edits = tree.takeCapturedEdits();
  ASSERT_EQ(saved_edits.size(), 1U);
  EXPECT_EQ(saved_edits.front().kind, EditKind::kMerge);

  ClockTreeModel replay(fixture.environment, std::move(fixture.nodes));
  ASSERT_TRUE(replay.replayEdit(saved_edits.front(), nullptr));
  EXPECT_EQ(replay.nodes()[keeper].driverData().children, tree.nodes()[keeper].driverData().children);
  EXPECT_EQ(replay.nodes()[keeper].driverData().cell, tree.nodes()[keeper].driverData().cell);
}

TEST(UnifiedOpt, RefinementReplayKeptInnocentSiblingsOfTheViolatingPath)
{
  for (const auto objective : {Objective::kFinalMerge, Objective::kCoalesce}) {
    SCOPED_TRACE(static_cast<int>(objective));
    TreeFixture fixture;
    if (objective == Objective::kCoalesce) {
      fixture.masters[0].liberty.output_cap_limit_pf = 0.015;
      fixture.masters[1].liberty.output_cap_limit_pf = 0.025;
      for (auto& table : fixture.masters[1].liberty.timing_arc.delay_tables) {
        std::ranges::fill(table.values, 0.1);
      }
    }
    const auto culprit = fixture.stage(0U, 3);
    const auto bad_child = fixture.stage(culprit, 3);
    const auto bad_sink = fixture.endpoint(bad_child, 3);
    const auto innocent = fixture.stage(0U, 43);
    const auto good_child = fixture.stage(innocent, 43);
    fixture.endpoint(good_child, 43);
    const auto untouched = fixture.stage(0U, 83);
    const auto untouched_child = fixture.stage(untouched, 83);
    fixture.endpoint(untouched_child, 83);
    const auto bad_keeper = fixture.stage(0U, 123);
    fixture.endpoint(fixture.stage(bad_keeper, 123), 123);
    const auto good_keeper = fixture.stage(0U, 163);
    fixture.endpoint(fixture.stage(good_keeper, 163), 163);
    ClockTreeModel trial(fixture.environment, fixture.nodes);
    trial.captureEdits();
    trial.trackSizingEdits();
    const auto baseline = trial.window();
    if (objective == Objective::kFinalMerge) {
      // The fixed early paths have no modeled stage delay to remove.
      fixture.nodes[bad_child].signal = signal(0.0);
      fixture.nodes[good_child].signal = signal(0.0);
      trial = ClockTreeModel(fixture.environment, fixture.nodes);
      trial.captureEdits();
      trial.trackSizingEdits();
      ASSERT_TRUE(trial.bypass(culprit, objective));
      ASSERT_TRUE(trial.bypass(innocent, objective));
    } else {
      ASSERT_TRUE(trial.merge(culprit, bad_keeper, objective));
      ASSERT_TRUE(trial.merge(innocent, good_keeper, objective));
    }
    auto edits = trial.takeCapturedEdits();
    ASSERT_EQ(edits.size(), 2U);
    EXPECT_EQ(trial.edits(), 2U);
    EXPECT_EQ(trial.sizingEdits(), objective == Objective::kCoalesce ? 2U : 0U);
    // Emulate a materialized skew drift after either checkpoint. Snapshot IDs
    // differ after retirement, but the names on the failing path are stable.
    const ClockEvalState before{.branches = fixture.nodes, .endpoints = baseline, .violations = {}, .clock_paths = {}};
    ClockEvalState after{.branches = trial.nodes(), .endpoints = baseline, .violations = {}, .clock_paths = {}};
    after.branches[bad_sink].signal.arrival[3] -= 0.12;
    const auto reverse_id = [&](NodeId id) -> NodeId { return id == kNoNode ? kNoNode : after.branches.size() - 1U - id; };
    std::ranges::reverse(after.branches);
    for (auto& branch : after.branches) {
      branch.parent = reverse_id(branch.parent);
      std::ranges::transform(branch.driverData().children, branch.editDriver().children.begin(), reverse_id);
    }
    after.endpoints.min[3] = trial.window(bad_sink).min[3] - 0.12;
    ExcludeRefinementCulprits(edits, before, after, 0.2 + kTimingEpsilonNs, 0.11);
    ASSERT_EQ(edits.size(), 1U);
    EXPECT_EQ(edits.front().target, innocent);
    ClockTreeModel replay(fixture.environment, std::move(fixture.nodes));
    replay.trackSizingEdits();
    ASSERT_TRUE(replay.replayEdit(edits.front(), &baseline));
    EXPECT_EQ(replay.edits(), 1U);
    EXPECT_EQ(replay.sizingEdits(), objective == Objective::kCoalesce ? 1U : 0U);
    EXPECT_TRUE(replay.nodes()[culprit].active);
    EXPECT_EQ(replay.nodes()[bad_child].parent, culprit);
    EXPECT_FALSE(replay.nodes()[innocent].active);
    EXPECT_EQ(replay.nodes()[untouched].driverData().children, (std::vector{untouched_child}));
  }
}

TEST(UnifiedOpt, PolishReducesSourceLoadOnlyForAnUnbufferedPort)
{
  constexpr double wire_cap_per_um = 0.001;
  constexpr NodeId port = 0U;
  // The port, the fixed sibling and the remote sink lie on the same row.
  // Pulling the remote buffer inward transfers wire from the port to its output.
  constexpr int sibling_x = 23;
  constexpr int remote_x = 803;
  for (const bool liberty_driven : {false, true}) {
    SCOPED_TRACE(liberty_driven);
    TreeFixture fixture(0.0, wire_cap_per_um);
    const auto sibling = fixture.stage(port, sibling_x);
    fixture.nodes[sibling].move = false;
    fixture.endpoint(sibling, sibling_x);
    const auto root = fixture.stage(port, remote_x);
    const auto sink = fixture.endpoint(root, remote_x);
    if (liberty_driven) {
      fixture.nodes[port].editDriver().cell = &fixture.masters.front().liberty;
    }
    const auto adjacent_wire = [&](const ClockTreeModel& tree) -> double {
      const auto& nodes = tree.nodes();
      return icts::ManhattanDbu(nodes[port].driverData().output, nodes[root].input) + icts::ManhattanDbu(nodes[root].driverData().output, nodes[sink].input);
    };
    const auto port_cap = [](const ClockTreeModel& tree) -> double {
      const auto& source = tree.nodes()[port];
      return std::max(source.driverData().cap_pf, source.driverData().timing_cap_pf);
    };
    const ClockTreeModel baseline(fixture.environment, fixture.nodes);
    ClockTreeModel tree(fixture.environment, fixture.nodes, baseline.area());
    tree.captureEdits();
    tree.trackSizingEdits();

    if (!liberty_driven) {
      ASSERT_TRUE(tree.scoreSourceLoadMove(root, baseline.nodes()[sibling].driverData().output));
      EXPECT_EQ(tree.edits(), 0U);
      EXPECT_EQ(tree.sizingEdits(), 0U);
    }

    RefineClockTree(tree);

    const auto edits = tree.takeCapturedEdits();
    if (liberty_driven) {
      const auto anchor = baseline.nodes()[sibling].driverData().output;
      EXPECT_FALSE(tree.move(root, anchor, std::nullopt, Objective::kSourceLoad));
      EXPECT_EQ(tree.nodes()[root].driverData().output, baseline.nodes()[root].driverData().output);
      EXPECT_DOUBLE_EQ(port_cap(tree), port_cap(baseline));
    } else {
      EXPECT_TRUE(
          std::ranges::any_of(edits, [&](const ClockTreeEdit& edit) -> bool { return edit.target == root && edit.objective == Objective::kSourceLoad; }));
      EXPECT_LT(tree.nodes()[root].driverData().output.get_x(), baseline.nodes()[root].driverData().output.get_x());
      EXPECT_LT(port_cap(tree), port_cap(baseline));
      EXPECT_LE(adjacent_wire(tree), adjacent_wire(baseline));
      EXPECT_LE(tree.window().latest(), baseline.window().latest() + kTimingEpsilonNs);
      EXPECT_LE(tree.window().skew(), baseline.window().skew() + kTimingEpsilonNs);
    }
  }
}

TEST(UnifiedOpt, PolishKeepsTheAreaEvenWithAnUnusedAllowance)
{
  TreeFixture fixture(0.0, 0.001);
  fixture.environment.nominal_slew_ns = 0.05;
  fixture.environment.robust_slew_limit_ns = 0.20;
  for (std::size_t strength = 0U; strength < fixture.masters.size(); ++strength) {
    auto& master = fixture.masters[strength];
    for (auto& table : master.liberty.timing_arc.delay_tables) {
      std::ranges::fill(table.values, 0.1);
    }
    for (auto& table : master.liberty.timing_arc.slew_tables) {
      table.values = strength == 0U ? std::vector{0.08, 0.48, 0.08, 0.48} : std::vector{0.03, 0.63, 0.03, 0.63};
    }
  }
  fixture.masters[1].geometry.width_dbu = 8;
  fixture.masters[1].geometry.output_offset_dbu = {7, 1};
  const auto leaf = [&](int x, int wire_length, double slew) -> NodeId {
    const auto id = fixture.stage(0U, x);
    fixture.endpoint(id, x + wire_length);
    fixture.nodes[id].editDriver().cap_pf = fixture.nodes[id].editDriver().timing_cap_pf = 0.01 + wire_length * 0.001 / 100.0;
    fixture.nodes[id].editDriver().output_slew.values.fill(slew);
    return id;
  };
  const auto larger_excess = leaf(3, 3500, 0.17);
  const auto better_efficiency = leaf(43, 2000, 0.14);
  const auto pin_dominated = leaf(83, 0, 0.10);
  const ClockTreeModel baseline(fixture.environment, fixture.nodes);
  ClockTreeModel no_allowance(fixture.environment, fixture.nodes, baseline.area());
  RefineClockTree(no_allowance);
  // Area-neutral geometry edits are legal even at the exact area ceiling.
  EXPECT_NEAR(no_allowance.area(), baseline.area(), kTolerance);
  EXPECT_LE(no_allowance.window().skew(), baseline.window().skew() + kTimingEpsilonNs);
  EXPECT_LE(no_allowance.window().latest(), baseline.window().latest() + kTimingEpsilonNs);

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes), baseline.area() + 1.0);
  RefineClockTree(tree);
  EXPECT_LE(tree.area(), baseline.area());
  for (const auto id : {better_efficiency, larger_excess, pin_dominated}) {
    EXPECT_EQ(no_allowance.nodes()[id].driverData().cell, &fixture.masters[0].liberty);
    EXPECT_EQ(tree.nodes()[id].driverData().cell, &fixture.masters[0].liberty);
  }
  EXPECT_LE(tree.window().skew(), baseline.window().skew() + kTimingEpsilonNs);
  EXPECT_LE(tree.window().latest(), baseline.window().latest() + kTimingEpsilonNs);
}

TEST(UnifiedOpt, RejectsCapSlewAndFanoutViolationsWithoutChangingTree)
{
  for (const auto rejected_rule : {0, 1, 2}) {
    TreeFixture fixture(0.5, 0.0001);
    const auto trunk = fixture.stage(0U);
    const auto first = fixture.stage(trunk, 403);
    const auto second = fixture.stage(trunk, 403);
    fixture.endpoint(first, 403);
    fixture.endpoint(second, 403);
    if (rejected_rule == 0) {
      fixture.nodes[0U].editDriver().cap_limit_pf = 0.02;
    } else if (rejected_rule == 1) {
      fixture.nodes[0U].editDriver().fanout_limit = 1U;
    } else {
      fixture.nodes[first].editInput().input_limit_ns = 0.05;
    }
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto before = tree.window();
    EXPECT_FALSE(tree.bypass(trunk)) << rejected_rule;
    EXPECT_EQ(tree.nodes()[trunk].driverData().children, (std::vector<NodeId>{first, second}));
    EXPECT_EQ(tree.window().max, before.max);
    EXPECT_FALSE(tree.changed());
  }
}

TEST(UnifiedOpt, UsefulDelayThresholdIsIndependentOfSkewTarget)
{
  for (const auto target : {0.032, 0.064}) {
    TreeFixture fixture(0.0, 0.0, target);
    fixture.environment.min_stage_delay_ns = 0.030;
    fixture.masters[1] = makeMaster("slightly_faster", 3.0, 0.0993);
    const auto stage = fixture.stage(0U);
    fixture.endpoint(stage);
    fixture.endpoint(stage, 23, 0.01, 0.2);
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    EXPECT_TRUE(tree.resize(stage, fixture.masters[1], Objective::kDelay));
  }
}

TEST(UnifiedOpt, RetainsJointAreaAndSkewRecoveryOnlyWithinBothTimingBounds)
{
  ClockEvalState before;
  before.endpoints = {.min = {0.0, 0.0, 0.20, 0.20}, .max = {0.0, 0.0, 0.40, 0.40}, .valid = 12U, .endpoints = 2U};
  before.area_um2 = 12.0;
  auto after = before;
  after.endpoints.min = {0.0, 0.0, 0.225, 0.225};
  after.endpoints.max = {0.0, 0.0, 0.411, 0.411};
  after.area_um2 = 11.0;
  EXPECT_TRUE(AcceptAreaRecovery(before, after, 0.40, 0.08));
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.395, 0.08));
  after.violations.slew = 1U;
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.40, 0.08));
  after.violations.slew = 0U;
  after.endpoints.min[3] = 0.20;
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.40, 0.08));
  after.endpoints.min[3] = 0.225;
  after.area_um2 = before.area_um2;
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.40, 0.08));
}

TEST(UnifiedOpt, SecondCycleUsesExactConfiguredSkewTarget)
{
  TimingWindow endpoints{.valid = 12U};
  constexpr double target = 0.08;
  endpoints.max[3] = std::nextafter(target, 0.0);
  EXPECT_FALSE(ExceedsSkewTarget(endpoints, target));
  endpoints.max[3] = target;
  EXPECT_FALSE(ExceedsSkewTarget(endpoints, target));
  endpoints.max[3] = std::nextafter(target, std::numeric_limits<double>::infinity());
  EXPECT_TRUE(ExceedsSkewTarget(endpoints, target));
}

TEST(UnifiedOpt, SecondDelayCheckpointKeepsCleanBoundedEditsWithoutRecovery)
{
  TreeFixture fixture;
  const auto critical = fixture.stage(0U);
  fixture.endpoint(critical, 3, 0.01, 0.2);
  const auto early = fixture.stage(0U, 23, 1U);
  fixture.endpoint(early, 23);
  fixture.nodes[critical].remove = false;
  fixture.nodes[early].remove = false;

  ClockTreeModel tree(fixture.environment, fixture.nodes, 6.0);
  ClockEvalState cp4{.branches = {}, .endpoints = tree.window(), .violations = {}, .area_um2 = tree.area(), .clock_paths = {}};
  OptimizeClockDelay(tree);
  EXPECT_EQ(tree.nodes()[critical].driverData().cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[early].driverData().cell, &fixture.masters[1].liberty);
  ClockEvalState cp5{.branches = {}, .endpoints = tree.window(), .violations = {}, .area_um2 = tree.area(), .clock_paths = {}};
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(cp4, cp5, cp4.area_um2));
  EXPECT_TRUE(AcceptAreaBudgetedDelayReduction(cp4, cp5, cp5.area_um2));
  cp5.area_um2 = cp4.area_um2;
  EXPECT_TRUE(AcceptAreaBudgetedDelayReduction(cp4, cp5, cp4.area_um2));
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(cp5, cp4, cp4.area_um2));
  auto wider = cp5;
  wider.endpoints.min[2] -= 0.01;
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(cp5, wider, cp4.area_um2));
  wider.endpoints.max[2] -= 0.002;
  wider.endpoints.max[3] -= 0.002;
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(cp5, wider, cp4.area_um2));
  cp5.violations.cap = 1;
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(cp4, cp5, cp4.area_um2));

  ClockTreeModel bounded(fixture.environment, std::move(fixture.nodes), cp4.area_um2);
  OptimizeClockDelay(bounded);
  EXPECT_EQ(bounded.nodes()[critical].driverData().cell, &fixture.masters[0].liberty);
  EXPECT_LE(bounded.area(), cp4.area_um2);
}

TEST(UnifiedOpt, SecondDelayCheckpointAcceptsFallGainWithinItsSkewBudget)
{
  const ClockEvalState before{.branches = {},
                              .endpoints = {.min = {0.0, 0.0, 0.8, 0.2}, .max = {0.0, 0.0, 0.9, 0.3}, .valid = 12U, .endpoints = 2U},
                              .violations = {},
                              .area_um2 = 6.0,
                              .clock_paths = {}};
  auto after = before;
  after.endpoints.max[3] = 0.28;
  after.endpoints.min[3] = 0.17;
  EXPECT_TRUE(AcceptAreaBudgetedDelayReduction(before, after, before.area_um2));
  after.endpoints.min[3] = 0.14;
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(before, after, before.area_um2));
  after = before;
  after.endpoints.max[3] = 0.31;
  after.endpoints.min[3] = 0.22;
  EXPECT_FALSE(AcceptAreaBudgetedDelayReduction(before, after, before.area_um2));
}

TEST(UnifiedOpt, BalanceCheckpointRetainsSkewOrAreaGainsWithoutLateGrowth)
{
  const ClockEvalState before{.branches = {},
                              .endpoints = {.min = {0.0, 0.0, 0.1, 0.1}, .max = {0.0, 0.0, 0.3, 0.3}, .valid = 12U, .endpoints = 2U},
                              .violations = {},
                              .area_um2 = 10.0,
                              .clock_paths = {}};
  auto after = before;
  after.area_um2 = 9.0;
  EXPECT_TRUE(AcceptSkewBalance(before, after));
  after.area_um2 = 12.0;
  EXPECT_FALSE(AcceptSkewBalance(before, after));
  after.endpoints.min[2] = after.endpoints.min[3] = 0.2;
  EXPECT_TRUE(AcceptSkewBalance(before, after));
  after.endpoints.max[2] += 0.01;
  EXPECT_FALSE(AcceptSkewBalance(before, after));
  after.endpoints.max[2] = before.endpoints.max[2];
  after.violations.slew = 1U;
  EXPECT_FALSE(AcceptSkewBalance(before, after));
}

TEST(UnifiedOpt, FinalAreaRecoveryUsesTheSdcSkewBoundaryAndConservesArrival)
{
  ClockEvalState before;
  before.endpoints = {.min = {0.0, 0.0, 0.200, 0.200}, .max = {0.0, 0.0, 0.400, 0.400}, .valid = 12U, .endpoints = 2U};
  before.area_um2 = 12.0;
  auto after = before;
  after.endpoints.min[3] = 0.196;
  after.area_um2 = 11.0;
  EXPECT_TRUE(AcceptFinalAreaRecovery(before, after, 0.204));
  EXPECT_FALSE(AcceptFinalAreaRecovery(before, after, 0.080));
  after.endpoints.min = {0.0, 0.0, 0.22, 0.22};
  after.endpoints.max = {0.0, 0.0, 0.401, 0.401};
  EXPECT_TRUE(AcceptFinalAreaRecovery(before, after, 0.080));
  EXPECT_FALSE(before.endpoints.acceptsFinalAreaRecovery(after.endpoints, 0.080, true));
  after.violations.cap = 1U;
  EXPECT_FALSE(AcceptFinalAreaRecovery(before, after, 0.080));
  after.violations.cap = 0U;
  after.area_um2 = before.area_um2;
  EXPECT_FALSE(AcceptFinalAreaRecovery(before, after, 0.080));
}

TEST(UnifiedOpt, FundingDownsizeCannotUseSlewCancellationToMaskAnEarlySiblingAdvance)
{
  for (const bool sibling_on_early_edge : {false, true}) {
    TreeFixture fixture;
    fixture.masters[1].liberty.input_cap_pf = 0.04;
    auto& parent_cell = fixture.masters[3].liberty;
    for (auto& table : parent_cell.timing_arc.delay_tables) {
      table.values = {0.06, 0.26, 0.06, 0.26};
    }
    for (auto& table : parent_cell.timing_arc.slew_tables) {
      table.values = {0.03, 0.23, 0.03, 0.23};
    }
    for (auto& table : fixture.masters[2].liberty.timing_arc.delay_tables) {
      table.values = {0.56, 0.56, 0.06, 0.06};
    }
    const auto fork = fixture.stage(0U, 3, 3U);
    const auto downsize = fixture.stage(fork, 23, 1U);
    const auto sibling = fixture.stage(fork, 43, 2U);
    fixture.nodes[sibling].signal.slew.fill(0.08);
    fixture.endpoint(sibling);
    fixture.endpoint(downsize, 23, 0.01, 0.15);
    const auto competing = fixture.stage(0U, 63);
    fixture.endpoint(competing, 63, 0.01, sibling_on_early_edge ? 0.10 : -0.03);
    fixture.endpoint(competing, 63, 0.01, 0.50);
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto before = tree.window();
    EXPECT_EQ(tree.resize(downsize, fixture.masters.front(), Objective::kSlewFundingDownsize), !sibling_on_early_edge);
    EXPECT_NEAR(tree.window().skew(), before.skew(), kTolerance);
    EXPECT_NEAR(tree.window().latest(), before.latest(), kTolerance);
  }
}

TEST(UnifiedOpt, RecoveryDownsizeProtectsOnlyTheSiblingAtRiskOnEachTimingState)
{
  for (std::size_t state = 0; state < TimingValues{}.size(); ++state) {
    SCOPED_TRACE(state);
    TreeFixture fixture;
    fixture.masters[1].liberty.input_cap_pf = 0.04;
    for (auto& table : fixture.masters[3].liberty.timing_arc.delay_tables) {
      table.values = {0.06, 0.26, 0.06, 0.26};
    }
    const auto fork = fixture.stage(0U, 3, 3U);
    const auto resized = fixture.stage(fork, 23, 1U);
    const auto sibling = fixture.stage(fork, 43, 2U);
    fixture.endpoint(resized, 23, 0.01, 0.15);
    fixture.endpoint(sibling);
    const auto reference = fixture.stage(0U, 63);
    const auto earliest = fixture.endpoint(reference);
    fixture.nodes[earliest].signal.arrival.fill(0.08);
    fixture.endpoint(reference, 63, 0.01, 0.50);

    ClockTreeModel with_slack(fixture.environment, fixture.nodes);
    ASSERT_TRUE(with_slack.resize(resized, fixture.masters.front(), Objective::kDownsize));
    EXPECT_NEAR(with_slack.area(), ClockTreeModel(fixture.environment, fixture.nodes).area() - 1.0, kTolerance);

    fixture.nodes[earliest].signal.arrival[state] = 0.15;
    ClockTreeModel protected_tree(fixture.environment, std::move(fixture.nodes));
    const auto before = protected_tree.window();
    EXPECT_FALSE(protected_tree.resize(resized, fixture.masters.front(), Objective::kDownsize));
    EXPECT_EQ(protected_tree.window().min, before.min);
    EXPECT_FALSE(protected_tree.changed());
  }
}

TEST(UnifiedOpt, RecoveryMergeProtectsAnUnchangedEarlySiblingOfTheDonor)
{
  TreeFixture fixture;
  for (auto& table : fixture.masters[3].liberty.timing_arc.delay_tables) {
    table.values = {0.06, 0.26, 0.06, 0.26};
  }
  const auto fork = fixture.stage(0U, 3, 3U);
  const auto donor = fixture.stage(fork, 23);
  const auto keeper = fixture.stage(fork, 43);
  const auto sibling = fixture.stage(fork, 63, 1U);
  const auto moved = fixture.stage(donor, 83);
  const auto kept = fixture.stage(keeper, 103);
  fixture.endpoint(moved, 83, 0.01, 0.15);
  fixture.endpoint(kept, 103, 0.01, 0.15);
  fixture.endpoint(sibling, 63);
  const auto reference = fixture.stage(0U, 123);
  const auto earliest = fixture.endpoint(reference, 123, 0.01, -0.02);
  fixture.endpoint(reference, 123, 0.01, 0.60);

  ClockTreeModel with_slack(fixture.environment, fixture.nodes);
  ASSERT_TRUE(with_slack.merge(donor, keeper, Objective::kRecovery));
  EXPECT_FALSE(with_slack.nodes()[donor].active);
  EXPECT_EQ(with_slack.nodes()[moved].parent, keeper);

  fixture.nodes[earliest].signal.arrival[1] = 0.13;
  ClockTreeModel protected_tree(fixture.environment, std::move(fixture.nodes));
  const auto before = protected_tree.window();
  EXPECT_FALSE(protected_tree.merge(donor, keeper, Objective::kRecovery));
  EXPECT_EQ(protected_tree.window().min, before.min);
  EXPECT_EQ(protected_tree.nodes()[moved].parent, donor);
  EXPECT_FALSE(protected_tree.changed());
}

TEST(UnifiedOpt, TrunkMergeCanUpsizeTheKeeperAndReplayTheChosenMaster)
{
  for (const auto objective : {Objective::kRecovery, Objective::kFinalMerge, Objective::kCriticalDelay}) {
    SCOPED_TRACE(static_cast<int>(objective));
    TreeFixture fixture;
    fixture.masters[0].liberty.output_cap_limit_pf = 0.015;
    fixture.masters[1].liberty.output_cap_limit_pf = 0.025;
    const auto donor = fixture.stage(0U, 23);
    const auto keeper = fixture.stage(0U, 43);
    const auto moved = fixture.stage(donor, 63);
    const auto kept = fixture.stage(keeper, 83);
    fixture.endpoint(moved, 63, 0.01, 0.10);
    fixture.endpoint(kept, 83, 0.01, 0.10);
    fixture.endpoint(fixture.stage(0U, 103), 103);
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    const double area = tree.area();
    const auto before = tree.window();
    tree.captureEdits();
    tree.trackSizingEdits();

    ASSERT_TRUE(tree.merge(donor, keeper, objective));
    EXPECT_EQ(tree.edits(), 1U);
    EXPECT_EQ(tree.sizingEdits(), 1U);
    EXPECT_FALSE(tree.nodes()[donor].active);
    EXPECT_EQ(tree.nodes()[moved].parent, keeper);
    EXPECT_EQ(tree.nodes()[keeper].driverData().cell, &fixture.masters[1].liberty);
    EXPECT_NEAR(area - tree.area(), 1.0, kTolerance);
    EXPECT_LT(tree.window().latest(), before.latest());

    const auto saved_edits = tree.takeCapturedEdits();
    ASSERT_EQ(saved_edits.size(), 1U);
    EXPECT_EQ(saved_edits.front().master_index, 1U);
    ClockTreeModel replay(fixture.environment, std::move(fixture.nodes));
    replay.trackSizingEdits();
    ASSERT_TRUE(replay.replayEdit(saved_edits.front(), nullptr));
    EXPECT_EQ(replay.edits(), 1U);
    EXPECT_EQ(replay.sizingEdits(), 1U);
    EXPECT_EQ(replay.nodes()[keeper].driverData().cell, tree.nodes()[keeper].driverData().cell);
    EXPECT_EQ(replay.nodes()[keeper].driverData().children, tree.nodes()[keeper].driverData().children);
    EXPECT_EQ(replay.window().max, tree.window().max);
  }
}

TEST(UnifiedOpt, ClosedTrunkRecenterPreservesDepthAndElectricalLimits)
{
  TreeFixture fixture(20.0, 0.001);
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.independent_routes = true;
  fixture.environment.compact_repaired_trunks = true;
  const auto trunk = fixture.stage(0U, 1003);
  const auto first = fixture.stage(trunk, 4003);
  const auto second = fixture.stage(trunk, 5003);
  fixture.endpoint(first, 4003);
  fixture.endpoint(second, 5003);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  const double exterior = icts::optimization::DriverExteriorDbu(tree.nodes(), trunk);
  const auto children = tree.nodes()[trunk].driverData().children;

  icts::optimization::CompactClosedRoutes(tree);

  EXPECT_LT(icts::optimization::DriverExteriorDbu(tree.nodes(), trunk), exterior);
  EXPECT_EQ(tree.nodes()[trunk].driverData().children, children);
  EXPECT_EQ(tree.window().generated_depth, before.generated_depth);
  EXPECT_LE(tree.window().latest(), before.latest() + kTolerance);
  for (const auto id : {NodeId{0U}, trunk}) {
    const auto& net = tree.nodes()[id].driverData();
    EXPECT_LE(net.full_track_trunk_load_pf, net.cap_limit_pf);
  }
}

TEST(UnifiedOpt, ParallelTrunkSplitRepricesBothInputsWithoutAddingDepth)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.preserve_closure_depth = true;
  fixture.masters[3].liberty.input_cap_pf = 0.03;
  fixture.masters[2].liberty.input_cap_pf = 0.11;
  fixture.nodes[0].editDriver().cap_limit_pf = 0.03;
  const auto donor = fixture.stage(0, 103, 3U);
  const auto near = fixture.stage(donor, 203, 2U);
  const auto far = fixture.stage(donor, 803, 2U);
  fixture.endpoint(near, 223);
  fixture.endpoint(far, 823);
  const auto sibling = fixture.nodes.size();
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto depth = tree.window().generated_depth;
  ASSERT_FALSE(tree.leaf(donor));
  ASSERT_GT(tree.utilization(donor, false), 1.0);
  ASSERT_TRUE(tree.splitBranch(donor, std::array{far}, {703, 101}, Objective::kMaterializedMargin));
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.window().generated_depth, depth);
  EXPECT_EQ(tree.nodes()[near].parent, donor);
  EXPECT_EQ(tree.nodes()[far].parent, sibling);
  EXPECT_NEAR(tree.nodes()[0].driverData().cap_pf, 0.02, kTolerance);
  for (auto id : {donor, sibling}) {
    EXPECT_EQ(tree.nodes()[id].driverData().cell, &fixture.masters[0].liberty);
    EXPECT_LE(tree.utilization(id, false), 1.0);
  }
}

TEST(UnifiedOpt, ParallelLeafSplitRepricesBothInputsUnderTheSupplyLimit)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.preserve_closure_depth = true;
  fixture.masters[3].liberty.input_cap_pf = 0.03;
  fixture.nodes[0].editDriver().cap_limit_pf = 0.03;
  const auto donor = fixture.stage(0, 103, 3U);
  const auto near = fixture.endpoint(donor, 203, 0.11);
  const auto far = fixture.endpoint(donor, 803, 0.11);
  const auto sibling = fixture.nodes.size();
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto depth = tree.window().generated_depth;
  ASSERT_GT(tree.utilization(donor, false), 1.0);
  ASSERT_TRUE(tree.splitBranch(donor, std::array{far}, {803, 101}, Objective::kMaterializedMargin));
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.window().generated_depth, depth);
  EXPECT_EQ(tree.nodes()[near].parent, donor);
  EXPECT_EQ(tree.nodes()[far].parent, sibling);
  EXPECT_NEAR(tree.nodes()[0].driverData().cap_pf, 0.02, kTolerance);
  for (auto id : {donor, sibling}) {
    EXPECT_EQ(tree.nodes()[id].driverData().cell, &fixture.masters[0].liberty);
    EXPECT_LE(tree.utilization(id, false), 1.0);
  }

  fixture.nodes[donor].resize = false;
  ClockTreeModel fixed(fixture.environment, fixture.nodes);
  EXPECT_FALSE(fixed.splitBranch(donor, std::array{far}, {803, 101}, Objective::kMaterializedMargin));
  EXPECT_EQ(fixed.nodes().size(), sibling);
  EXPECT_EQ(fixed.nodes()[far].parent, donor);
  EXPECT_FALSE(fixed.changed());
}

TEST(UnifiedOpt, ElectricalRetryUsesMeasuredReceiverSlewOnlyOnAnUnchangedSiblingNet)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  Design design;
  Wrapper wrapper;
  icts::ClockRowRepair repair(design, wrapper, {});
  fixture.environment.row_repair = &repair;
  fixture.environment.preserve_closure_depth = true;
  fixture.masters[3].liberty.input_cap_pf = 0.04;
  const auto focus = fixture.stage(0U, 103);
  const auto child = fixture.stage(focus, 203, 3U);
  const auto load = fixture.endpoint(child, 303);
  const auto sibling = fixture.stage(focus, 403);
  const auto pin = fixture.endpoint(sibling, 503);
  fixture.nodes[focus].editDriver().cap_limit_pf = 0.03;
  // Local Liberty predicts the same slew before and after the edit.
  // The measured sibling pin has margin even though the model alone does not.
  fixture.nodes[pin].signal.slew.fill(0.04);
  fixture.nodes[pin].editInput().input_limit_ns = 0.045;
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  ASSERT_TRUE(tree.downsizeTrunkReceiver(focus));
  EXPECT_NEAR(tree.nodes()[pin].signal.electricalSlew().values[0], 0.04, kTolerance);
  EXPECT_EQ(tree.nodes()[sibling].driverData().cell, fixture.nodes[sibling].driverData().cell);

  // The resized driver cannot borrow that calibration from its old master.
  fixture.nodes[load].signal.slew.fill(0.04);
  fixture.nodes[load].editInput().input_limit_ns = 0.045;
  ClockTreeModel blocked(fixture.environment, fixture.nodes);
  EXPECT_FALSE(blocked.downsizeTrunkReceiver(focus));
  EXPECT_FALSE(blocked.changed());
}

TEST(UnifiedOpt, TrunkReceiverDownsizeRelievesTheDriverAndChecksTheReceiverAtomically)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.preserve_closure_depth = true;
  fixture.masters[3].liberty.input_cap_pf = 0.04;
  fixture.masters[2].liberty.input_cap_pf = 0.02;
  const auto focus = fixture.stage(0U, 103);
  const auto child = fixture.stage(focus, 203, 3U);
  fixture.endpoint(child, 303, 0.11);
  fixture.nodes[focus].editDriver().cap_limit_pf = 0.03;
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto depth = tree.window().generated_depth;
  const auto supply = tree.nodes()[0].driverData().timing_cap_pf;
  ASSERT_GT(tree.utilization(focus, false), 1.0);
  ASSERT_TRUE(tree.downsizeTrunkReceiver(focus));
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.nodes()[child].driverData().cell, &fixture.masters[2].liberty);
  EXPECT_EQ(tree.nodes()[focus].input, fixture.nodes[focus].input);
  EXPECT_DOUBLE_EQ(tree.nodes()[0].driverData().timing_cap_pf, supply);
  EXPECT_EQ(tree.window().generated_depth, depth);
  EXPECT_LE(tree.utilization(focus, false), 1.0);
  EXPECT_LE(tree.utilization(child, false), 1.0);

  for (auto& master : fixture.masters) {
    if (master.liberty.input_cap_pf < 0.04) {
      master.liberty.output_cap_limit_pf = 0.10;
    }
  }
  ClockTreeModel blocked(fixture.environment, fixture.nodes);
  EXPECT_FALSE(blocked.downsizeTrunkReceiver(focus));
  EXPECT_FALSE(blocked.changed());
  EXPECT_EQ(blocked.nodes()[child].driverData().cell, &fixture.masters[3].liberty);
  EXPECT_EQ(blocked.nodes()[child].input, fixture.nodes[child].input);
}

TEST(UnifiedOpt, RejectedLateSizeIsPrunedOnlyOnTheUnchangedTree)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kDelayReduction;
  fixture.masters[1].liberty.input_cap_pf = 0.04;
  fixture.nodes[0].editDriver().cap_limit_pf = 0.02;
  const auto id = fixture.stage(0U, 103);
  fixture.endpoint(id, 303);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  ASSERT_FALSE(tree.resizeLateSubtree(id, fixture.masters[1]));
  ASSERT_EQ(tree.clockPathWork().late_cap, 1U);
  EXPECT_FALSE(tree.resizeLateSubtree(id, fixture.masters[1]));
  EXPECT_EQ(tree.clockPathWork().late_pruned, 1U);
  EXPECT_EQ(tree.clockPathWork().late_trials, 1U);
  tree.protectClockPaths({}, fixture.environment.target_ns);
  EXPECT_FALSE(tree.resizeLateSubtree(id, fixture.masters[1]));
  EXPECT_EQ(tree.clockPathWork().late_trials, 2U);
}

TEST(UnifiedOpt, TrunkReceiverPullShortensTheFarthestMovableArmAndKeepsTheSupplyFixed)
{
  TreeFixture fixture(20.0, 0.001);
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.preserve_closure_depth = true;
  const auto focus = fixture.stage(0U, 103);
  const auto near = fixture.stage(focus, 503);
  const auto far = fixture.stage(focus, 8103);
  fixture.endpoint(near, 503);
  fixture.endpoint(far, 8103);
  fixture.nodes[far].editDriver().cap_limit_pf = 0.016;
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const auto depth = tree.window().generated_depth;
  const auto supply = tree.nodes()[0].driverData().timing_cap_pf;
  const auto load = tree.nodes()[focus].driverData().timing_cap_pf;
  ASSERT_GT(supply, 0.0);
  ASSERT_GT(load, 0.0);
  const auto pin = tree.nodes()[far].input;
  ASSERT_TRUE(tree.pullTrunkReceiver(focus));
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.window().generated_depth, depth);
  EXPECT_EQ(tree.nodes()[near].input, fixture.nodes[near].input);
  EXPECT_EQ(tree.nodes()[focus].input, fixture.nodes[focus].input);
  EXPECT_LT(tree.nodes()[far].input.get_x(), pin.get_x());
  EXPECT_GT(tree.nodes()[far].input.get_x(), std::midpoint(pin.get_x(), tree.nodes()[focus].input.get_x()));
  EXPECT_LE(tree.utilization(far, false), 1.0);
  EXPECT_LT(tree.nodes()[focus].driverData().timing_cap_pf, load);
  EXPECT_DOUBLE_EQ(tree.nodes()[0].driverData().timing_cap_pf, supply);
}

TEST(UnifiedOpt, InteriorTrunksCanMoveTogetherUnderTheSupplyCap)
{
  TreeFixture fixture(20.0, 0.001);
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.independent_routes = true;
  fixture.environment.compact_repaired_trunks = true;
  fixture.nodes[0U].input = fixture.nodes[0U].editDriver().output = {1803, 101};
  const auto supply = fixture.stage(0U, 1003);
  const auto interior = fixture.stage(supply, 2203);
  const auto first = fixture.stage(interior, 4203);
  const auto second = fixture.stage(interior, 4403);
  fixture.endpoint(first, 4203);
  fixture.endpoint(second, 4403);
  fixture.nodes[supply].editDriver().cap_limit_pf = 0.034;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto position = [&](NodeId id) { return tree.nodes()[id].driverData().output; };
  const auto extension
      = [&] { return icts::optimization::DriverExteriorDbu(tree.nodes(), supply) + icts::optimization::DriverExteriorDbu(tree.nodes(), interior); };
  const auto original_supply = position(supply);
  const auto original_depth = tree.window().generated_depth;
  const auto original_extension = extension();
  ASSERT_FALSE(tree.move(interior, {4203, 101}, std::nullopt, Objective::kTrunkRecenter));
  EXPECT_EQ(position(supply), original_supply);

  ASSERT_TRUE(tree.moveChain(std::array{interior, supply}, std::array{Point<int>{4203, 101}, Point<int>{2603, 101}}, Objective::kTrunkRecenter));

  EXPECT_NE(position(supply), original_supply);
  EXPECT_LT(extension(), original_extension);
  EXPECT_EQ(tree.window().generated_depth, original_depth);
  for (const auto id : {NodeId{0U}, supply, interior}) {
    const auto& net = tree.nodes()[id].driverData();
    EXPECT_LE(net.full_track_trunk_load_pf, net.cap_limit_pf);
  }
}

TEST(UnifiedOpt, InteriorUnaryTrunkSharesASiblingWithoutChangingSinkDepths)
{
  TreeFixture fixture(20.0, 0.001);
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.independent_routes = true;
  fixture.environment.compact_repaired_trunks = true;
  const auto supply = fixture.stage(0U, 2703);
  const auto donor = fixture.stage(supply, 1103);
  const auto keeper = fixture.stage(supply, 1003);
  const auto moved = fixture.stage(donor, 3503);
  const auto retained = fixture.stage(keeper, 3303);
  const auto first_sink = fixture.endpoint(moved, 3503);
  const auto second_sink = fixture.endpoint(retained, 3303);
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  const std::array depths{tree.depth(first_sink), tree.depth(second_sink)};
  const auto original_area = tree.area();
  tree.captureEdits();

  ASSERT_TRUE(tree.mergeTrunksAt(donor, keeper, {3103, 101}));

  EXPECT_FALSE(tree.nodes()[donor].active);
  EXPECT_EQ(tree.nodes()[moved].parent, keeper);
  EXPECT_EQ(tree.nodes()[retained].parent, keeper);
  EXPECT_EQ((std::array{tree.depth(first_sink), tree.depth(second_sink)}), depths);
  EXPECT_LT(tree.area(), original_area);
  for (const auto id : {supply, keeper}) {
    const auto& net = tree.nodes()[id].driverData();
    EXPECT_LE(net.full_track_trunk_load_pf, net.cap_limit_pf);
  }

  const auto edits = tree.takeCapturedEdits();
  ASSERT_EQ(edits.size(), 1U);
  ClockTreeModel replay(fixture.environment, std::move(fixture.nodes));
  ASSERT_TRUE(replay.replayEdit(edits.front(), nullptr));
  EXPECT_EQ(replay.nodes()[keeper].driverData().output, tree.nodes()[keeper].driverData().output);
  EXPECT_EQ(replay.nodes()[keeper].driverData().children, tree.nodes()[keeper].driverData().children);
}

TEST(UnifiedOpt, JointBypassRecentersParentWhenDirectBypassExceedsCap)
{
  for (const bool resize_parent : {false, true}) {
    SCOPED_TRACE(resize_parent);
    TreeFixture fixture(20.0, 0.001);
    fixture.masters.front().liberty.output_cap_limit_pf = 0.04;
    const auto parent = fixture.stage(0U, 3);
    const auto repeater = fixture.stage(parent, 2203, resize_parent ? 1U : 0U);
    const auto child = fixture.stage(repeater, 4203);
    if (resize_parent) {
      fixture.nodes[child].editInput().pin_cap_pf = 0.05;
    }
    const auto endpoint = fixture.endpoint(child, 4203);
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    tree.trackSizingEdits();
    const auto before = tree.window();
    EXPECT_FALSE(tree.bypass(repeater));
    EXPECT_EQ(tree.nodes()[child].parent, repeater);
    EXPECT_EQ(tree.window().max, before.max);
    const auto parent_pose = tree.nodes()[parent].driverData().placement;
    if (!parent_pose) {
      FAIL() << "Expected a placed parent";
    }

    ASSERT_TRUE(tree.bypassWithParentRecenter(repeater, Objective::kCriticalDelay));
    EXPECT_EQ(tree.edits(), 1U);
    EXPECT_EQ(tree.sizingEdits(), resize_parent ? 1U : 0U);
    EXPECT_EQ(tree.nodes()[parent].driverData().cell, &fixture.masters[resize_parent ? 1U : 0U].liberty);
    EXPECT_FALSE(tree.nodes()[repeater].active);
    EXPECT_EQ(tree.nodes()[child].parent, parent);
    const auto recentered = tree.nodes()[parent].driverData().placement;
    if (!recentered) {
      FAIL() << "Expected a recentered parent placement";
    }
    EXPECT_NE(recentered->origin, parent_pose->origin);
    EXPECT_LE(tree.nodes()[parent].driverData().cap_pf, tree.nodes()[parent].driverData().cap_limit_pf);
    EXPECT_LT(tree.window(endpoint).latest(), before.latest());
    EXPECT_LT(tree.window().latest(), before.latest());
  }
}

TEST(UnifiedOpt, LateParentMergesTwoEarlySiblingRepeaters)
{
  TreeFixture fixture;
  auto& source = fixture.masters[3].liberty;
  for (auto& table : source.timing_arc.delay_tables) {
    table.values = {0.02, 0.42, 0.02, 0.42};
  }
  fixture.nodes.front().editDriver().cell = &source;
  const auto first = fixture.stage(0U, 43);
  const auto second = fixture.stage(0U, 83);
  fixture.endpoint(fixture.stage(first, 63), 63);
  fixture.endpoint(fixture.stage(second, 103), 103);
  fixture.endpoint(fixture.stage(0U, 123), 123, 0.01, 0.16);
  for (auto& node : fixture.nodes) {
    node.move = node.resize = false;
  }
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  const auto area = tree.area();

  OptimizeClockDelay(tree);

  EXPECT_NE(tree.nodes()[first].active, tree.nodes()[second].active);
  EXPECT_EQ(tree.nodes().front().driverData().children.size(), 2U);
  EXPECT_LT(tree.window().latest(), before.latest());
  EXPECT_LT(tree.area(), area);
}

TEST(UnifiedOpt, DelayReductionMovesABacktrackingForkTowardItsRectilinearMedian)
{
  TreeFixture fixture(30.0, 0.00015);
  const auto fork = fixture.stage(0U, 4003);
  for (const int x : {403, 603, 803}) {
    const auto leaf = fixture.stage(fork, x);
    fixture.endpoint(leaf, x, 0.01, x == 803 ? 0.14 : 0.0);
    fixture.nodes[leaf].move = fixture.nodes[leaf].reconnect = false;
  }
  for (auto& node : fixture.nodes) {
    node.resize = false;
  }
  const auto old_output = fixture.nodes[fork].driverData().output;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto median = tree.medianAnchor(0U, tree.nodes()[fork].driverData().children);
  const auto before = tree.window();
  ASSERT_EQ(median, (Point<int>{601, 101}));

  OptimizeClockDelay(tree);

  EXPECT_LT(tree.window().latest(), before.latest());
  EXPECT_LT(icts::ManhattanDbu(tree.nodes()[fork].driverData().output, median), icts::ManhattanDbu(old_output, median));
  EXPECT_LE(icts::ManhattanDbu(tree.nodes()[fork].driverData().output, median), 4.0);
}

TEST(UnifiedOpt, RecoveryMergeRepricesTheOutputOfAReparentedDriver)
{
  TreeFixture fixture;
  // Any alternative keeper is at least as expensive as the two originals.
  fixture.masters[2].liberty.area_um2 = fixture.masters[0].liberty.area_um2 + fixture.masters[1].liberty.area_um2;
  for (auto& table : fixture.masters[1].liberty.timing_arc.slew_tables) {
    table.values = {0.05, 0.45, 0.05, 0.45};
  }
  for (auto& table : fixture.masters[2].liberty.timing_arc.delay_tables) {
    table.axes[0].values = {0.05, 0.5};
    table.values = {0.06, 0.06, 0.96, 0.96};
  }
  const auto donor = fixture.stage(0U, 23);
  const auto keeper = fixture.stage(0U, 43, 1U);
  const auto moved = fixture.stage(donor, 63, 2U);
  const auto kept = fixture.stage(keeper, 83);
  const auto moved_endpoint = fixture.endpoint(moved, 63);
  fixture.nodes[moved_endpoint].macro = true;
  fixture.endpoint(kept, 83);
  const auto reference = fixture.stage(0U, 103);
  fixture.endpoint(reference, 103, 0.01, -0.05);
  const auto other_late = fixture.endpoint(reference, 103, 0.01, 0.07);

  for (const auto objective : {Objective::kRecovery, Objective::kFinalMerge}) {
    ClockTreeModel protected_tree(fixture.environment, fixture.nodes);
    const auto before = protected_tree.window();
    EXPECT_FALSE(protected_tree.merge(donor, keeper, objective));
    EXPECT_EQ(protected_tree.nodes()[moved].parent, donor);
    EXPECT_EQ(protected_tree.window().max, before.max);
    EXPECT_FALSE(protected_tree.changed());

    auto with_slack = fixture.nodes;
    with_slack[other_late].signal.arrival.fill(0.30);
    ClockTreeModel safe(fixture.environment, std::move(with_slack));
    safe.trackSizingEdits();
    const auto safe_before = safe.window();
    const auto moved_before = safe.window(moved_endpoint);
    ASSERT_TRUE(safe.merge(donor, keeper, objective));
    EXPECT_EQ(safe.edits(), 1U);
    EXPECT_EQ(safe.sizingEdits(), 0U);
    EXPECT_EQ(safe.nodes()[keeper].driverData().cell, &fixture.masters[1].liberty);
    EXPECT_EQ(safe.nodes()[moved].parent, keeper);
    EXPECT_GT(safe.window(moved_endpoint).max[2], moved_before.max[2]);
    EXPECT_EQ(safe.window().max, safe_before.max);
  }
}

TEST(UnifiedOpt, CollapsesAUnaryRepeaterOnlyWhenItsDelayIsRedundant)
{
  for (const bool has_headroom : {false, true}) {
    SCOPED_TRACE(has_headroom);
    TreeFixture fixture;
    const auto repeater = fixture.stage(0U, 23);
    const auto receiver = fixture.stage(repeater, 43);
    fixture.endpoint(receiver, 43);
    const auto reference = fixture.stage(0U, 63);
    fixture.endpoint(reference, 63, 0.01, has_headroom ? -0.05 : 0.05);
    fixture.endpoint(reference, 63, 0.01, 0.40);

    ClockTreeModel tree(fixture.environment, fixture.nodes);
    tree.trackSizingEdits();
    const auto before = tree.window();
    EXPECT_EQ(tree.bypass(repeater, Objective::kRepeaterCollapse), has_headroom);
    EXPECT_EQ(tree.edits(), has_headroom ? 1U : 0U);
    EXPECT_EQ(tree.sizingEdits(), 0U);
    EXPECT_EQ(tree.nodes()[repeater].active, !has_headroom);
    EXPECT_EQ(tree.nodes()[receiver].parent, has_headroom ? 0U : repeater);
    EXPECT_EQ(tree.window().max, before.max);
    EXPECT_EQ(tree.window().skew(), before.skew());
  }
}

TEST(UnifiedOpt, CommittedCouplingSkipsRepeatDriveSweepButKeepsTopologyRecovery)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kPowerAreaRecovery;
  const auto early = fixture.stage(0U, 23, 1U);
  fixture.endpoint(early, 23);
  const auto late = fixture.stage(0U, 43, 2U);
  fixture.endpoint(late, 43, 0.01, 0.40);
  fixture.nodes[early].remove = false;
  fixture.nodes[late].remove = fixture.nodes[late].resize = false;
  ClockTreeModel full(fixture.environment, fixture.nodes);
  ClockTreeModel funded(fixture.environment, fixture.nodes);
  RecoverClockArea(full, true);
  RecoverClockArea(funded, true, true);
  EXPECT_LT(full.area(), funded.area());
  EXPECT_EQ(funded.edits(), 0U);

  TreeFixture padded;
  padded.environment.checkpoint = Checkpoint::kPowerAreaRecovery;
  const auto parent = padded.stage(0U, 3);
  padded.nodes[parent].remove = false;
  const auto pad = padded.stage(parent, 23);
  padded.nodes[pad].balancing = true;
  const auto receiver = padded.stage(pad, 43);
  padded.endpoint(receiver, 43);
  const auto reference = padded.stage(0U, 63);
  padded.endpoint(reference, 63, 0.01, -0.05);
  padded.endpoint(reference, 63, 0.01, 0.40);
  ClockTreeModel tree(padded.environment, padded.nodes);
  RecoverClockArea(tree, true, true);
  EXPECT_FALSE(tree.nodes()[pad].active);
  EXPECT_EQ(tree.nodes()[receiver].parent, parent);
}

TEST(UnifiedOpt, FinalAreaRecoveryRemovesOnlyPaddingWithEarlyArrivalHeadroom)
{
  for (const bool has_headroom : {false, true}) {
    SCOPED_TRACE(has_headroom);
    TreeFixture fixture;
    const auto parent = fixture.stage(0U, 3);
    fixture.nodes[parent].remove = false;
    const auto pad = fixture.stage(parent, 23);
    fixture.nodes[pad].balancing = true;
    const auto receiver = fixture.stage(pad, 43);
    fixture.endpoint(receiver, 43);
    const auto reference = fixture.stage(0U, 63);
    fixture.endpoint(reference, 63, 0.01, has_headroom ? -0.05 : 0.12);
    fixture.endpoint(reference, 63, 0.01, 0.40);

    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto before = tree.window();
    RecoverClockArea(tree, true);
    EXPECT_EQ(tree.nodes()[pad].active, !has_headroom);
    EXPECT_EQ(tree.nodes()[receiver].parent, has_headroom ? parent : pad);
    EXPECT_EQ(tree.window().min, before.min);
    EXPECT_EQ(tree.window().max, before.max);
  }
}

TEST(UnifiedOpt, DontTouchClockNetDisablesBranchEditNet)
{
  const auto library
      = (std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "data_manager/adapter/fast_sta/FastSTAContracts.lib").string();
  dmInst->get_config().set_lib_paths({library});
  ASSERT_TRUE(dmInst->readLib({library}));
  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"GOODBUF", "SLOWBUF", "BADBUF", "SEQ"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(1000U);
    master->set_height(1000U);
  }
  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);

  Pin source("clk", PinType::kIn, {0, 0}, nullptr, nullptr, true);
  Inst buf("b0", "SLOWBUF", InstType::kBuffer, {500, 0});
  Pin buf_a("A", PinType::kIn, {500, 0}, &buf);
  Pin buf_y("Y", PinType::kOut, {500, 0}, &buf);
  buf.add_pin(&buf_a);
  buf.add_pin(&buf_y);
  Inst sink("ff0", "SEQ", InstType::kFlipFlop, {1000, 0});
  Pin sink_ck("CLK", PinType::kIn, {1000, 0}, &sink);
  sink.add_pin(&sink_ck);
  Design design;
  auto* root_net = design.makeNet("root");
  root_net->set_driver(&source);
  root_net->set_loads({&buf_a});
  auto* sub_net = design.makeNet("sub");
  sub_net->set_driver(&buf_y);
  sub_net->set_loads({&sink_ck});
  auto* clock = design.makeClock("clock", "root");
  clock->set_clock_period_ns(1.0);
  clock->set_clock_source(&source);
  clock->set_clock_source_net(root_net);
  clock->add_net(root_net);
  clock->add_net(sub_net);
  clock->add_load(&sink_ck);
  ASSERT_TRUE(clock->addPropagationArc({.inst = &buf, .input_pin = &buf_a, .output_pin = &buf_y, .origin = ClockPropagationOrigin::kSynthesized}).ok());

  SdcClockData protection;
  protection.edit_constraints_resolved = true;
  protection.dont_touch_nets.insert("sub");
  design.applyEditConstraints(protection);

  const FastStaClockRouteGeometry route{
      .design_dbu_per_um = 1000,
      .clock_nets
      = {{.net_name = "root",
          .routed_segments = {{.begin = {0, 0}, .end = {500, 0}, .resistance_ohm = 1, .capacitance_pf = 0.001, .electrical_values_valid = true}}},
         {.net_name = "sub",
          .routed_segments = {{.begin = {500, 0}, .end = {1000, 0}, .resistance_ohm = 1, .capacitance_pf = 0.001, .electrical_values_valid = true}}}}};
  FastSTA sta;
  FastStaEnvironment env{.wrapper = &wrapper,
                         .dbu_per_um = 1000,
                         .routing_layer = 1,
                         .root_input_slew_ns = 0.05,
                         .max_cap_pf = 0.5,
                         .max_fanout_count = 16U,
                         .max_buf_tran_ns = 0.5,
                         .max_sink_tran_ns = 0.5};
  sta.bindEnvironment(env);
  const auto built = sta.buildContext({.clock = clock, .route_geometry = &route, .require_power = false});
  ASSERT_TRUE(built.context_id.has_value()) << built.failure_reason;

  ClockOptContext facts{};
  facts.environment.fanout_limit = 16U;
  const auto snap = EvaluateClockState(design, *clock, wrapper, facts, sta, *built.context_id, 0.5, {0.5, 0.5});
  ASSERT_TRUE(snap.has_value());
  const auto root_branch = std::ranges::find(snap->branches, std::string{"root"}, &Branch::netName);
  const auto sub_branch = std::ranges::find(snap->branches, std::string{"sub"}, &Branch::netName);
  ASSERT_NE(root_branch, snap->branches.end());
  ASSERT_NE(sub_branch, snap->branches.end());
  EXPECT_TRUE(root_branch->edit_net);
  EXPECT_FALSE(sub_branch->edit_net);
  EXPECT_FALSE(sub_branch->remove);
  EXPECT_FALSE(sub_branch->reconnect);
}

TEST(UnifiedOpt, PerEdgeSlewLimitUtilizationAndCandidateChecksMatchEachEdge)
{
  TreeFixture fixture;
  auto& root = fixture.nodes[0];
  root.editInput().input_limit_by_edge_ns = {0.02, 0.10};
  root.editDriver().output_limit_by_edge_ns = {0.02, 0.10};
  root.editInput().input_limit_ns = root.editDriver().output_limit_ns = 0.02;
  root.editDriver().cap_pf = root.editDriver().timing_cap_pf = 0.05;
  root.signal.slew = {0.015, 0.060, 0.015, 0.060};
  root.editDriver().output_slew.values = {0.015, 0.060, 0.015, 0.060};
  const auto leaf = fixture.endpoint(0, 100);
  fixture.nodes[leaf].editInput().input_limit_by_edge_ns = {0.02, 0.10};
  fixture.nodes[leaf].editInput().input_limit_ns = 0.02;
  fixture.nodes[leaf].signal.slew = {0.015, 0.060, 0.015, 0.060};

  const ClockTreeModel tree(fixture.environment, fixture.nodes);
  // 0.015/0.02 = 0.75 (rise) and 0.060/0.10 = 0.60 (fall), never 0.060/0.02 = 3.0.
  EXPECT_NEAR(tree.utilization(0), 0.75, 1e-9);
}

TEST(UnifiedOpt, InsertAndResizeRepairViolationsAboveSourceSlewWithinElectricalLimits)
{
  Config config;
  config.set_max_buf_tran(0.10);
  config.set_sdc_max_transition_ns(0.10);
  config.set_sdc_clock_transition_ns("clock", 0.02);
  const auto hard_slew = ClockSlewLimitByEdge(config, {}, "clock");
  EXPECT_EQ(hard_slew, (std::array{0.10, 0.10}));
  const auto configure = [&](TreeFixture& fixture) -> void {
    fixture.environment.slew_limit_by_edge_ns = hard_slew;
    fixture.environment.slew_limit_ns = config.get_max_buf_tran();
    fixture.environment.slew_target_ns = config.get_clock_buf_tran("clock");
    fixture.environment.robust_slew_limit_ns = config.get_clock_buf_tran("clock");
    fixture.nodes.front().signal.slew.fill(0.02);
    fixture.nodes.front().editDriver().output_slew.values.fill(0.02);
    for (auto& master : fixture.masters) {
      master.liberty.input_slew_limit_ns = 0.10;
      master.liberty.output_slew_limit_ns = 0.10;
      for (auto& table : master.liberty.timing_arc.slew_tables) {
        std::ranges::fill(table.values, 0.04);
      }
    }
  };

  TreeFixture fanout;
  configure(fanout);
  fanout.environment.fanout_limit = 2U;
  fanout.nodes.front().editDriver().fanout_limit = 2U;
  const std::array group{fanout.endpoint(0, 103), fanout.endpoint(0, 107)};
  fanout.endpoint(0, 203);
  ClockTreeModel inserted(fanout.environment, fanout.nodes);
  inserted.trackSizingEdits();
  ASSERT_GT(inserted.utilization(0, false), 1.0);
  ASSERT_TRUE(inserted.insert(0U, group, {103, 101}, Objective::kMargin, std::numeric_limits<double>::infinity()));
  EXPECT_EQ(inserted.edits(), 1U);
  EXPECT_EQ(inserted.sizingEdits(), 0U);
  EXPECT_LE(inserted.utilization(0, false), 1.0);
  EXPECT_NEAR(inserted.lateOutputSlew(fanout.nodes.size()), 0.04, kTolerance);

  TreeFixture cap;
  configure(cap);
  cap.masters.front().liberty.output_cap_limit_pf = 0.025;
  cap.masters[1].geometry.width_dbu = 8;
  cap.masters[1].geometry.output_offset_dbu = {7, 1};
  const auto stage = cap.stage(0, 103);
  const auto terminal = cap.endpoint(stage, 203, 0.04);
  cap.nodes[stage].signal.slew.fill(0.02);
  cap.nodes[stage].editDriver().output_slew.values.fill(0.04);
  cap.nodes[terminal].signal.slew.fill(0.04);
  for (const bool track : {false, true}) {
    SCOPED_TRACE(track);
    ClockTreeModel resized(cap.environment, cap.nodes);
    if (track) {
      resized.trackSizingEdits();
    }
    ASSERT_GT(resized.utilization(stage, false), 1.0);
    ASSERT_TRUE(resized.resize(stage, cap.masters[1], Objective::kMargin));
    ASSERT_TRUE(resized.nodes()[stage].driverData().placement.has_value());
    EXPECT_NE(resized.nodes()[stage].driverData().placement->origin, cap.nodes[stage].driverData().placement->origin);
    EXPECT_EQ(resized.edits(), 1U);
    EXPECT_EQ(resized.sizingEdits(), track ? 1U : 0U);
    EXPECT_LE(resized.utilization(stage, false), 1.0);
    EXPECT_NEAR(resized.lateOutputSlew(stage), 0.04, kTolerance);
  }

  TreeFixture critical;
  configure(critical);
  const auto clean_stage = critical.stage(0, 103);
  const auto clean_terminal = critical.endpoint(clean_stage, 203, 0.015);
  critical.nodes[clean_stage].signal.slew.fill(0.015);
  critical.nodes[clean_stage].editDriver().output_slew.values.fill(0.015);
  critical.nodes[clean_terminal].signal.slew.fill(0.015);
  ClockTreeModel protected_delay(critical.environment, critical.nodes);
  EXPECT_FALSE(protected_delay.resize(clean_stage, critical.masters[1], Objective::kCriticalDelay));
}

TEST(UnifiedOpt, DownsizeSubtreeStageRosterMatchesAncestryScan)
{
  using namespace icts::optimization;
  std::vector<Branch> branches(10U);
  const auto link = [&](NodeId parent, std::initializer_list<NodeId> children) {
    branches[parent].editDriver().children = children;
    for (const auto child : children) {
      branches[child].parent = parent;
    }
  };
  link(0U, {5U, 1U});
  link(1U, {6U, 3U});
  link(5U, {2U, 4U});
  link(7U, {9U, 8U});
  for (NodeId id = 0; id < branches.size(); ++id) {
    branches[id].generated = true;
    branches[id].resize = true;
    branches[id].editDriver().net = BranchName("branch");
  }
  branches[2U].active = false;
  branches[6U].resize = false;
  // The retired child reference must follow its current parent.
  branches[7U].editDriver().children.push_back(4U);

  std::vector<NodeId> traversal;
  for (const auto root : {0U, 1U, 5U, 7U}) {
    std::vector<NodeId> reference;
    for (NodeId id = 0U; id < branches.size(); ++id) {
      const auto& stage = branches[id];
      if (!stage.active || !stage.driver() || !stage.generated || !stage.resize) {
        continue;
      }
      auto parent = id;
      while (parent != kNoNode && parent != root) {
        parent = branches[parent].parent;
      }
      if (parent == root) {
        reference.push_back(id);
      }
    }
    CollectDownsizeSubtreeStages(branches, root, traversal);
    std::ranges::sort(traversal);
    EXPECT_EQ(traversal, reference);
  }
}

TEST(UnifiedOpt, StraightensDetouredUnaryChainsBeforeSkewBalanceAndProtectsBalancingStages)
{
  TreeFixture fixture(30.0, 0.00015);
  CellPlacementEnvironment multi_row{
      .core = {0, 0, 22000, 1000},
      .rows = {{.name = "row",
                .site_name = "site",
                .origin = {0, 100},
                .count_x = 5500,
                .count_y = 100,
                .pitch_x_dbu = 4,
                .pitch_y_dbu = 4,
                .site_width_dbu = 4,
                .site_height_dbu = 4}},
      .placed_instances = {},
      .reserved_rects = {},
      .fence_regions = {},
      .blockages = {},
      .input_instance_names = {},
  };
  fixture.environment.placement = LocalLegalization::prepareCellEnvironment(multi_row);

  const auto place_at = [&](NodeId id, const Point<int>& origin) -> void {
    fixture.nodes[id].editDriver().placement->origin = origin;
    fixture.nodes[id].input = origin + fixture.masters[0].geometry.input_offset_dbu;
    fixture.nodes[id].editDriver().output = origin + fixture.masters[0].geometry.output_offset_dbu;
  };

  // Shallow fast leaf sets the global min arrival so multi-stage non-critical
  // trunks can straighten before SkewBalance without widening clock skew.
  const auto fast = fixture.stage(0U, 103);
  fixture.endpoint(fast, 103);

  // Critical reference branch ensures the detoured non-critical branches carry positive late slack.
  const auto crit = fixture.stage(0U, 3003, 0U, 0.8);
  fixture.endpoint(crit, 3003, 0.01, 0.0);

  // 1-hop V-detoured non-balancing buffer.
  const auto v_parent = fixture.stage(0U, 203);
  const auto v_buf = fixture.stage(v_parent, 403);
  place_at(v_buf, {400, 300});
  fixture.endpoint(v_buf, 603);

  // 2-hop U-detoured non-balancing unary chain.
  const auto u_parent = fixture.stage(0U, 1003);
  const auto u1 = fixture.stage(u_parent, 1103);
  const auto u2 = fixture.stage(u1, 1303);
  place_at(u1, {1100, 400});
  place_at(u2, {1300, 400});
  fixture.endpoint(u2, 1503);

  // Detoured balancing stage must stay protected.
  const auto bal_parent = fixture.stage(0U, 2003);
  const auto bal_buf = fixture.stage(bal_parent, 2103);
  place_at(bal_buf, {2100, 300});
  fixture.nodes[bal_buf].balancing = true;
  fixture.endpoint(bal_buf, 2203);

  for (auto& node : fixture.nodes) {
    node.resize = false;
    node.remove = false;
  }

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  OptimizeClockDelay(tree);

  EXPECT_EQ(tree.nodes()[v_buf].driverData().output.get_y(), 101);
  EXPECT_GE(tree.nodes()[v_buf].driverData().output.get_x(), 203);
  EXPECT_LE(tree.nodes()[v_buf].driverData().output.get_x(), 603);

  EXPECT_EQ(tree.nodes()[u1].driverData().output.get_y(), 101);
  EXPECT_EQ(tree.nodes()[u2].driverData().output.get_y(), 101);
  EXPECT_GE(tree.nodes()[u1].driverData().output.get_x(), 1003);
  EXPECT_LE(tree.nodes()[u2].driverData().output.get_x(), 1503);

  EXPECT_EQ(tree.nodes()[bal_buf].driverData().output, (Point<int>{2103, 301}));
  EXPECT_LE(tree.window().latest(), before.latest() + kTimingEpsilonNs);
  EXPECT_TRUE(before.preservesDelaySkewBudget(tree.window()));
}

TEST(UnifiedOpt, StraightenClockChainsIgnoresLocalPinOffsetWithinCellQuantization)
{
  TreeFixture fixture(30.0, 0.00015);
  CellPlacementEnvironment multi_row{
      .core = {0, 0, 22000, 1000},
      .rows = {{.name = "row",
                .site_name = "site",
                .origin = {0, 100},
                .count_x = 5500,
                .count_y = 100,
                .pitch_x_dbu = 4,
                .pitch_y_dbu = 4,
                .site_width_dbu = 4,
                .site_height_dbu = 4}},
      .placed_instances = {},
      .reserved_rects = {},
      .fence_regions = {},
      .blockages = {},
      .input_instance_names = {},
  };
  fixture.environment.placement = LocalLegalization::prepareCellEnvironment(multi_row);

  // Place buf collinearly between parent (output x=203,y=101) and child (input x=603,y=101)
  // shifted vertically by only 4 DBU (well within 2*(width+height) cell quantization).
  const auto parent = fixture.stage(0U, 203);
  const auto buf = fixture.stage(parent, 400);
  if (auto& placement = fixture.nodes[buf].editDriver().placement; placement.has_value()) {
    placement->origin = {400, 104};
  } else {
    FAIL() << "Expected buffer placement";
  }
  fixture.nodes[buf].input = Point<int>{400, 104} + fixture.masters[0].geometry.input_offset_dbu;
  fixture.nodes[buf].editDriver().output = Point<int>{400, 104} + fixture.masters[0].geometry.output_offset_dbu;
  fixture.endpoint(buf, 603);

  for (auto& node : fixture.nodes) {
    node.resize = false;
    node.remove = false;
  }

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  OptimizeClockDelay(tree);
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_EQ(tree.nodes()[buf].driverData().output.get_y(), 104 + fixture.masters[0].geometry.output_offset_dbu.get_y());
}

TEST(UnifiedOpt, StraightenClockChainsScopedToTouchedNodes)
{
  TreeFixture fixture(30.0, 0.00015);
  CellPlacementEnvironment multi_row{
      .core = {0, 0, 22000, 1000},
      .rows = {{.name = "row",
                .site_name = "site",
                .origin = {0, 100},
                .count_x = 5500,
                .count_y = 100,
                .pitch_x_dbu = 4,
                .pitch_y_dbu = 4,
                .site_width_dbu = 4,
                .site_height_dbu = 4}},
      .placed_instances = {},
      .reserved_rects = {},
      .fence_regions = {},
      .blockages = {},
      .input_instance_names = {},
  };
  fixture.environment.placement = LocalLegalization::prepareCellEnvironment(multi_row);

  const auto fast = fixture.stage(0U, 103);
  fixture.endpoint(fast, 103);
  const auto crit = fixture.stage(0U, 3003, 0U, 0.8);
  fixture.endpoint(crit, 3003, 0.01, 0.0);

  const auto parent = fixture.stage(0U, 203);
  const auto buf = fixture.stage(parent, 400);
  if (auto& placement = fixture.nodes[buf].editDriver().placement; placement.has_value()) {
    placement->origin = {400, 300};
  } else {
    FAIL() << "Expected buffer placement";
  }
  fixture.nodes[buf].input = Point<int>{400, 300} + fixture.masters[0].geometry.input_offset_dbu;
  fixture.nodes[buf].editDriver().output = Point<int>{400, 300} + fixture.masters[0].geometry.output_offset_dbu;
  fixture.endpoint(buf, 603);

  for (auto& node : fixture.nodes) {
    node.resize = false;
    node.remove = false;
  }

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  std::vector<std::uint8_t> untouched_mask(tree.nodes().size(), 0U);
  untouched_mask[crit] = 1U;
  StraightenClockChains(tree, Objective::kStraighten, untouched_mask);
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_EQ(tree.nodes()[buf].driverData().output.get_y(), 300 + fixture.masters[0].geometry.output_offset_dbu.get_y());

  untouched_mask[buf] = 1U;
  StraightenClockChains(tree, Objective::kStraighten, untouched_mask);
  EXPECT_GT(tree.edits(), 0U);
  EXPECT_EQ(tree.nodes()[buf].driverData().output.get_y(), 101);
}

TEST(UnifiedOpt, RefineClockTreeStraightensPostBalanceDetourChain)
{
  TreeFixture fixture(30.0, 0.001);
  CellPlacementEnvironment multi_row{
      .core = {0, 0, 22000, 1000},
      .rows = {{.name = "row",
                .site_name = "site",
                .origin = {0, 100},
                .count_x = 5500,
                .count_y = 100,
                .pitch_x_dbu = 4,
                .pitch_y_dbu = 4,
                .site_width_dbu = 4,
                .site_height_dbu = 4}},
      .placed_instances = {},
      .reserved_rects = {},
      .fence_regions = {},
      .blockages = {},
      .input_instance_names = {},
  };
  fixture.environment.placement = LocalLegalization::prepareCellEnvironment(multi_row);

  const auto place_at = [&](NodeId id, const Point<int>& origin) -> void {
    fixture.nodes[id].editDriver().placement->origin = origin;
    fixture.nodes[id].input = origin + fixture.masters[0].geometry.input_offset_dbu;
    fixture.nodes[id].editDriver().output = origin + fixture.masters[0].geometry.output_offset_dbu;
  };

  // Fast and critical reference branches bracket the detoured chain's timing window.
  const auto fast = fixture.stage(0U, 103);
  fixture.endpoint(fast, 103);
  const auto crit = fixture.stage(0U, 3003, 0U, 0.8);
  fixture.endpoint(crit, 3003, 0.01, 0.0);

  const auto start = fixture.stage(0U, 403, 0U, 0.05);
  fixture.nodes[start].editDriver().cap_limit_pf = 0.012;
  const auto b1 = fixture.stage(start, 403);
  place_at(b1, {400, 104});
  const auto b2 = fixture.stage(b1, 103);
  place_at(b2, {100, 300});
  const auto b3 = fixture.stage(b2, 103);
  place_at(b3, {100, 400});
  const auto end = fixture.stage(b3, 1003);
  place_at(end, {1000, 400});
  fixture.endpoint(end, 1003);

  for (auto& node : fixture.nodes) {
    node.resize = false;
    node.remove = false;
  }
  fixture.nodes[fast].move = false;
  fixture.nodes[crit].move = false;
  fixture.nodes[start].move = false;
  fixture.nodes[end].move = false;

  auto nodes_copy = fixture.nodes;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.captureEdits();
  const auto before = tree.window();
  RefineClockTree(tree);

  EXPECT_GE(tree.nodes()[b2].driverData().output.get_x(), tree.nodes()[start].driverData().output.get_x());
  EXPECT_LE(tree.nodes()[b2].driverData().output.get_x(), tree.nodes()[end].input.get_x());
  EXPECT_GE(tree.nodes()[b3].driverData().output.get_x(), tree.nodes()[start].driverData().output.get_x());
  EXPECT_LE(tree.nodes()[b3].driverData().output.get_x(), tree.nodes()[end].input.get_x());
  EXPECT_LE(tree.window().latest(), before.latest() + kTimingEpsilonNs);
  EXPECT_LE(tree.window().skew(), before.skew() + kTimingEpsilonNs);

  const auto captured = tree.takeCapturedEdits();
  const auto chain_edit = std::ranges::find(captured, EditKind::kMoveChain, &ClockTreeEdit::kind);
  ASSERT_NE(chain_edit, captured.end());

  ClockTreeModel replayed(fixture.environment, std::move(nodes_copy));
  EXPECT_TRUE(replayed.replayEdit(*chain_edit, nullptr));
  EXPECT_EQ(replayed.nodes()[b2].driverData().output, tree.nodes()[b2].driverData().output);
  EXPECT_EQ(replayed.nodes()[b3].driverData().output, tree.nodes()[b3].driverData().output);
}

TEST(UnifiedOpt, StraightenClockChainsFallsBackToHalfClamp)
{
  TreeFixture fixture(200.0, 0.002);
  CellPlacementEnvironment multi_row{
      .core = {0, 0, 22000, 1000},
      .rows = {{.name = "row",
                .site_name = "site",
                .origin = {0, 100},
                .count_x = 5500,
                .count_y = 100,
                .pitch_x_dbu = 4,
                .pitch_y_dbu = 4,
                .site_width_dbu = 4,
                .site_height_dbu = 4}},
      .placed_instances = {},
      .reserved_rects = {},
      .fence_regions = {},
      .blockages = {},
      .input_instance_names = {},
  };
  fixture.environment.placement = LocalLegalization::prepareCellEnvironment(multi_row);

  const auto place_at = [&](NodeId id, const Point<int>& origin) -> void {
    fixture.nodes[id].editDriver().placement->origin = origin;
    fixture.nodes[id].input = origin + fixture.masters[0].geometry.input_offset_dbu;
    fixture.nodes[id].editDriver().output = origin + fixture.masters[0].geometry.output_offset_dbu;
  };

  // Detoured chain starts at 0.665 ns vs fast at 0.600 ns (65 ps early headroom).
  // Full clamp (x -> 1103) speeds it up by ~88 ps and blows fast's skew floor;
  // half clamp (x -> 603) speeds it up by ~54 ps and stays within skew budget.
  const auto fast = fixture.stage(0U, 103);
  fixture.endpoint(fast, 103, 0.01, 0.40);
  const auto crit = fixture.stage(0U, 103, 0U, 0.80);
  fixture.endpoint(crit, 103, 0.01, 0.0);

  const auto start = fixture.stage(0U, 1103, 0U, 0.265);
  place_at(start, {1100, 100});
  const auto b1 = fixture.stage(start, 103);
  place_at(b1, {100, 200});
  const auto b2 = fixture.stage(b1, 103);
  place_at(b2, {100, 300});
  const auto end = fixture.stage(b2, 1103);
  place_at(end, {1100, 400});
  fixture.endpoint(end, 1103);

  for (auto& node : fixture.nodes) {
    node.resize = false;
    node.remove = false;
  }

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  StraightenClockChains(tree, Objective::kPolish);

  EXPECT_GT(tree.edits(), 0U);
  EXPECT_GT(tree.nodes()[b1].driverData().output.get_x(), 103);
  EXPECT_LT(tree.nodes()[b1].driverData().output.get_x(), 1101);
  EXPECT_GT(tree.nodes()[b2].driverData().output.get_x(), 103);
  EXPECT_LT(tree.nodes()[b2].driverData().output.get_x(), 1101);
  EXPECT_LE(tree.window().latest(), before.latest() + kTimingEpsilonNs);
  EXPECT_LE(tree.window().skew(), before.skew() + kTimingEpsilonNs);
}

TEST(UnifiedOpt, BypassRejectsMergingTrunkWhenChildWireSlewExceedsRobustLimit)
{
  for (const bool strict_robust_slew : {true, false}) {
    SCOPED_TRACE(strict_robust_slew);
    TreeFixture fixture(200.0, 0.001);
    fixture.environment.robust_slew_limit_ns = strict_robust_slew ? 0.04 : 0.25;
    const auto parent = fixture.stage(0U, 3);
    const auto repeater = fixture.stage(parent, 1003);
    const auto child = fixture.stage(repeater, 2003);
    fixture.endpoint(child, 2003);
    for (auto& node : fixture.nodes) {
      node.move = false;
      node.resize = false;
    }

    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto bypassed = tree.bypass(repeater, Objective::kCriticalDelay);
    EXPECT_EQ(bypassed, !strict_robust_slew);
    EXPECT_EQ(tree.nodes()[repeater].active, strict_robust_slew);
    EXPECT_EQ(tree.nodes()[child].parent, strict_robust_slew ? repeater : parent);
    if (!strict_robust_slew) {
      const double child_wire_slew = tree.nodes()[child].signal.slew[2] - tree.nodes()[parent].driverData().output_slew.values[2];
      EXPECT_GT(child_wire_slew, icts::RobustTrunkWireSlewLimit(0.04));
      EXPECT_LE(child_wire_slew, icts::RobustTrunkWireSlewLimit(0.25));
    }
  }
}

TEST(UnifiedOpt, ElectricalRepairSplitsDriverOfPreservedClockBranchesWithoutAddingDepth)
{
  for (const bool allow_repair_reconnect : {true, false}) {
    SCOPED_TRACE(allow_repair_reconnect ? "reconnectable preserved gates" : "protected preserved gates");
    Design design;
    Wrapper wrapper;
    icts::ClockRowRepair repair(design, wrapper, {});
    TreeFixture fixture(20.0, 0.001);
    fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
    fixture.environment.preserve_closure_depth = true;
    fixture.environment.row_repair = &repair;

    const auto supply = fixture.stage(0U, 103, 3U);
    const auto donor = fixture.stage(supply, 233, 3U);
    const auto add_preserved_gate = [&](int x) {
      const auto gate = fixture.stage(donor, x);
      auto& branch = fixture.nodes[gate];
      branch.generated = false;
      branch.clock_gate = true;
      branch.move = false;
      branch.resize = false;
      branch.remove = false;
      branch.reconnect = false;
      branch.repair_reconnect = allow_repair_reconnect;
      branch.edit_net = false;
      branch.editInput().pin_cap_pf = 0.025;
      fixture.endpoint(gate, x);
      return gate;
    };
    const auto near_gate = add_preserved_gate(203);
    const auto far_gate = add_preserved_gate(263);

    // Donor (already at the midpoint and largest master) drives two fixed clock
    // gates whose combined pin capacitance (0.050 pF) exceeds its 0.040 pF limit;
    // only a depth-preserving sibling split under supply can close the DRV.
    fixture.nodes[supply].editDriver().cap_limit_pf = 0.08;
    fixture.nodes[donor].editDriver().cap_limit_pf = 0.04;
    fixture.nodes[donor].editDriver().driver_cap_limit_pf = 0.04;
    fixture.nodes[donor].editDriver().full_track_trunk_load_pf = 0.056;
    fixture.nodes[donor].materialized_output_drv = true;

    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto before_depth = tree.window().generated_depth;
    ASSERT_GT(tree.nodes()[donor].driverData().full_track_trunk_load_pf, tree.nodes()[donor].driverData().cap_limit_pf);

    RepairClockDrv(tree, std::array{donor}, true);

    EXPECT_EQ(tree.window().generated_depth, before_depth);
    if (allow_repair_reconnect) {
      EXPECT_GT(tree.edits(), 0U);
      EXPECT_LE(tree.nodes()[donor].driverData().full_track_trunk_load_pf, tree.nodes()[donor].driverData().cap_limit_pf);
      EXPECT_NE(tree.nodes()[near_gate].parent, tree.nodes()[far_gate].parent);
      const auto sibling = tree.nodes()[far_gate].parent == donor ? tree.nodes()[near_gate].parent : tree.nodes()[far_gate].parent;
      EXPECT_EQ(tree.nodes()[sibling].parent, supply);
      EXPECT_LE(tree.nodes()[sibling].driverData().full_track_trunk_load_pf, tree.nodes()[sibling].driverData().cap_limit_pf);
    } else {
      EXPECT_EQ(tree.edits(), 0U);
      EXPECT_EQ(tree.nodes()[near_gate].parent, donor);
      EXPECT_EQ(tree.nodes()[far_gate].parent, donor);
    }
  }
}

TEST(UnifiedOpt, BalancedSetupSlackFloorPreservesWnsAndPassingPaths)
{
  // Already-passing checks never become negative.
  EXPECT_DOUBLE_EQ(BalancedSetupSlackFloor(0.15, -0.50, -100.0, 0.20), 0.0);
  EXPECT_DOUBLE_EQ(BalancedSetupSlackFloor(0.0, -0.50, -100.0, 0.20), 0.0);
  // Global WNS check is never allowed to regress.
  EXPECT_DOUBLE_EQ(BalancedSetupSlackFloor(-100.0, -101.0, -100.0, 0.20), -100.0);
  // Non-WNS negative check with accidental useful-skew bonus may relinquish
  // only down to slack_at_zero_skew - skew_target (clamped at setup_wns_floor).
  EXPECT_DOUBLE_EQ(BalancedSetupSlackFloor(-9.0, -10.0, -100.0, 0.20), -10.20);
  // Non-WNS negative check already hurt by skew does not regress further.
  EXPECT_DOUBLE_EQ(BalancedSetupSlackFloor(-10.8, -10.0, -100.0, 0.20), -10.8);
}

TEST(UnifiedOpt, IndependentRouteSkewBalancePadsEarlyBranchAcrossNegativePreCtsSetup)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  fixture.environment.independent_routes = true;
  fixture.environment.target_ns = 0.01;
  fixture.environment.padding_skew_bound_ns = 0.11;
  fixture.environment.padding_depth_limit = 4U;

  const auto early_leaf = fixture.stage(0U, 23);
  const auto early_sink = fixture.endpoint(early_leaf, 23);
  const auto late_trunk = fixture.stage(0U, 63);
  const auto late_leaf = fixture.stage(late_trunk, 83);
  const auto late_sink = fixture.endpoint(late_leaf, 83, 0.01, 0.20);
  for (auto& node : fixture.nodes) {
    node.resize = node.move = false;
  }

  // WNS setup path is hurt by skew (late launch -> early capture).
  // Non-WNS negative setup path has accidental useful-skew bonus (early -> late).
  // Hold path must remain strictly non-negative.
  const std::array paths{
      ClockPathBudget{.late = late_sink, .early = early_sink, .slack_at_zero_skew_ns = -50.0, .kind = FastStaTimingCheckKind::kSetup},
      ClockPathBudget{.late = early_sink, .early = late_sink, .slack_at_zero_skew_ns = -10.0, .kind = FastStaTimingCheckKind::kSetup},
      ClockPathBudget{.late = late_sink, .early = early_sink, .slack_at_zero_skew_ns = 0.50, .kind = FastStaTimingCheckKind::kHold},
  };
  const double ceiling = 100.0;
  ClockTreeModel tree(fixture.environment, fixture.nodes, ceiling);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  const auto before = tree.window();
  ASSERT_GT(before.skew(), *fixture.environment.padding_skew_bound_ns);

  BalanceClockSkew(tree, ceiling);

  EXPECT_LT(tree.window().skew(), before.skew());
  EXPECT_LE(tree.window().skew(), *fixture.environment.padding_skew_bound_ns + kTolerance);
  EXPECT_LE(tree.window().latest(), before.latest() + kTolerance);
  EXPECT_GT(tree.nodes().size(), fixture.nodes.size());
  EXPECT_TRUE(tree.preservesPaddedClockPaths());
}

TEST(UnifiedOpt, IndependentRouteSkewBalancePadsMutuallyTimedEarlySiblings)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  fixture.environment.independent_routes = true;
  fixture.environment.target_ns = 0.01;
  // Padding target is smaller than one single padding stage (~0.10 ns),
  // e.g., a slower cell library where a single balancing buffer exceeds the skew bound.
  fixture.environment.padding_skew_bound_ns = 0.05;
  fixture.environment.padding_depth_limit = 5U;

  const auto early_a_leaf = fixture.stage(0U, 23);
  const auto early_a = fixture.endpoint(early_a_leaf, 23);
  const auto early_b_leaf = fixture.stage(0U, 43);
  const auto early_b = fixture.endpoint(early_b_leaf, 43);
  const auto late_trunk = fixture.stage(0U, 83);
  const auto late_leaf = fixture.stage(late_trunk, 103);
  const auto late_sink = fixture.endpoint(late_leaf, 103, 0.01, 0.25);
  for (auto& node : fixture.nodes) {
    node.resize = node.move = false;
  }

  // Two early siblings have a mutual negative non-WNS setup check (early_a <-> early_b).
  // Padding early_a alone temporarily opens ~0.10 ns skew > padding_skew_bound_ns (0.05 ns),
  // which must be permitted within the group's skew ceiling (~0.35 ns) so both siblings
  // can step up sequentially without deadlocking.
  const std::array paths{
      ClockPathBudget{.late = late_sink, .early = early_a, .slack_at_zero_skew_ns = -50.0, .kind = FastStaTimingCheckKind::kSetup},
      ClockPathBudget{.late = early_a, .early = early_b, .slack_at_zero_skew_ns = -10.0, .kind = FastStaTimingCheckKind::kSetup},
      ClockPathBudget{.late = early_b, .early = early_a, .slack_at_zero_skew_ns = -10.0, .kind = FastStaTimingCheckKind::kSetup},
      ClockPathBudget{.late = late_sink, .early = early_a, .slack_at_zero_skew_ns = 0.50, .kind = FastStaTimingCheckKind::kHold},
      ClockPathBudget{.late = late_sink, .early = early_b, .slack_at_zero_skew_ns = 0.50, .kind = FastStaTimingCheckKind::kHold},
  };
  const double ceiling = 100.0;
  ClockTreeModel tree(fixture.environment, fixture.nodes, ceiling);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  const auto before = tree.window();
  ASSERT_GT(before.skew(), 0.20);

  BalanceClockSkew(tree, ceiling);

  EXPECT_LT(tree.window().skew(), before.skew() - 0.15);
  EXPECT_LE(tree.window().latest(), before.latest() + kTolerance);
  EXPECT_TRUE(tree.preservesPaddedClockPaths());
}

TEST(UnifiedOpt, IndependentRouteSkewBalancePrefersLateShorteningOverEarlyWeakening)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kSkewBalance;
  fixture.environment.independent_routes = true;
  fixture.environment.target_ns = 0.08;
  fixture.environment.padding_skew_bound_ns = 0.08;
  fixture.environment.min_stage_delay_ns = 0.03;

  // Early leg has a strong (downsizeable) buffer; late leg has a weak
  // (upsizeable) buffer. Initial skew is ~0.095 ns (0.015 ns above target,
  // less than one fastest stage delay). BalanceClockSkew must accelerate the
  // late leg first rather than weakening the early trunk or adding pads.
  const auto early_trunk = fixture.stage(0U, 23, 2U);
  const auto early_sink = fixture.endpoint(early_trunk, 23);
  const auto late_trunk = fixture.stage(0U, 63, 0U);
  const auto late_sink = fixture.endpoint(late_trunk, 63, 0.01, 0.055);
  const std::array paths{
      ClockPathBudget{.late = late_sink, .early = early_sink, .slack_at_zero_skew_ns = 1.0, .kind = FastStaTimingCheckKind::kSetup},
      ClockPathBudget{.late = late_sink, .early = early_sink, .slack_at_zero_skew_ns = 0.5, .kind = FastStaTimingCheckKind::kHold},
  };
  const double ceiling = 100.0;
  ClockTreeModel tree(fixture.environment, fixture.nodes, ceiling);
  tree.protectClockPaths(paths, fixture.environment.target_ns);
  const auto before = tree.window();
  const auto early_area_before = tree.nodes()[early_trunk].driverData().cell->area_um2;
  ASSERT_GT(before.skew(), fixture.environment.target_ns);
  ASSERT_LT(before.skew(), fixture.environment.target_ns + fixture.environment.min_stage_delay_ns);

  BalanceClockSkew(tree, ceiling);

  EXPECT_LT(tree.window().latest(), before.latest() - kTolerance);
  EXPECT_LT(tree.window().skew(), before.skew() - kTolerance);
  EXPECT_DOUBLE_EQ(tree.nodes()[early_trunk].driverData().cell->area_um2, early_area_before);
  EXPECT_EQ(tree.nodes().size(), fixture.nodes.size());
}

TEST(UnifiedOpt, RepairClockDrvTracksAndSkipsStalledNets)
{
  TreeFixture fixture;
  fixture.environment.checkpoint = Checkpoint::kElectricalClosure;
  fixture.environment.preserve_closure_depth = true;
  fixture.masters[0].liberty.output_cap_limit_pf = 0.02;

  const auto driver = fixture.stage(0U, 23, 0U);
  const auto sink = fixture.endpoint(driver, 23);
  fixture.nodes[sink].editInput().pin_cap_pf = 0.05;
  fixture.nodes[driver].editDriver().cap_limit_pf = 0.02;
  fixture.nodes[driver].editDriver().driver_cap_limit_pf = 0.02;
  fixture.nodes[driver].editDriver().cap_pf = 0.05;
  // Lock every edit dimension so the targeted net cannot be repaired.
  fixture.nodes[driver].move = fixture.nodes[driver].resize = fixture.nodes[driver].remove = fixture.nodes[driver].reconnect = false;
  fixture.nodes[driver].edit_net = false;
  fixture.nodes[driver].materialized_output_drv = true;

  ClockTreeModel tree(fixture.environment, fixture.nodes, 100.0);
  std::unordered_set<std::string> stalled;
  RepairClockDrv(tree, std::array{driver}, true, nullptr, &stalled);
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_TRUE(stalled.contains(tree.nodes()[driver].netName()));

  // Unlock the net and verify skip_nets prevents re-visiting it.
  fixture.nodes[driver].resize = true;
  fixture.nodes[driver].edit_net = true;
  ClockTreeModel skipped_tree(fixture.environment, fixture.nodes, 100.0);
  RepairClockDrv(skipped_tree, std::array{driver}, true, &stalled, nullptr);
  EXPECT_EQ(skipped_tree.edits(), 0U);

  // Without skip_nets, a repairable net is edited and must not be marked stalled.
  ClockTreeModel repaired_tree(fixture.environment, fixture.nodes, 100.0);
  std::unordered_set<std::string> repaired_stalled;
  RepairClockDrv(repaired_tree, std::array{driver}, true, nullptr, &repaired_stalled);
  EXPECT_GT(repaired_tree.edits(), 0U);
  EXPECT_FALSE(repaired_stalled.contains(repaired_tree.nodes()[driver].netName()));
}

TEST(UnifiedOpt, NegativeHoldReextractionToleranceIsStrictlyBounded)
{
  // Passing hold paths and coupled-route clocks never receive extra tolerance.
  EXPECT_DOUBLE_EQ(NegativeHoldReextractionToleranceNs(true, 0.0, 0.15, 0.45), kTimingEpsilonNs);
  EXPECT_DOUBLE_EQ(NegativeHoldReextractionToleranceNs(true, 0.05, 0.15, 0.45), kTimingEpsilonNs);
  EXPECT_DOUBLE_EQ(NegativeHoldReextractionToleranceNs(false, -0.03, 0.15, 0.45), kTimingEpsilonNs);
  EXPECT_DOUBLE_EQ(NegativeHoldReextractionToleranceNs(true, -0.03, 0.0, 0.45), kTimingEpsilonNs);

  // Sub-picosecond jitter on a pre-existing negative hold path is absorbed
  // when independent-route skew improves significantly, capped strictly at 1 ps.
  const double large_gain_tol = NegativeHoldReextractionToleranceNs(true, -0.034, 0.15, 0.45);
  EXPECT_DOUBLE_EQ(large_gain_tol, kTimingEpsilonNs + 0.001);
  EXPECT_GT(large_gain_tol, 0.00017);
  EXPECT_LT(large_gain_tol, 0.00349);

  // Smaller skew improvements or tighter reference skew scale down proportionally.
  EXPECT_NEAR(NegativeHoldReextractionToleranceNs(true, -0.034, 0.05, 0.45), kTimingEpsilonNs + 0.0005, 1e-12);
  EXPECT_NEAR(NegativeHoldReextractionToleranceNs(true, -0.034, 0.15, 0.08), kTimingEpsilonNs + 0.0004, 1e-12);
}

}  // namespace
}  // namespace icts::optimization
