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
#include "synthesis/clustering/ClusterSynthesizer.hh"
#include "synthesis/optimization/ClockEvalState.hh"
#include "synthesis/optimization/ClockOptimizer.hh"
#include "synthesis/optimization/ClockTreeModel.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "timing/FastSTADmpCeff.hh"
#include "toolkit/io/TestArtifactIO.hh"

namespace icts::optimization {
namespace {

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
      const auto branch = std::ranges::find(eval_state->branches, name, &Branch::input_pin);
      ASSERT_NE(branch, eval_state->branches.end());
      EXPECT_DOUBLE_EQ(branch->input_limit_ns, expected_max);
    }
  }
}

TEST(UnifiedOpt, UnavailablePhysicalCheckpointRestoresBalancingAndRequiresLegalIncumbent)
{
  ClockOptContext facts{};
  facts.balancing_cells = {"speculative"};
  std::vector<ClockEvalState> retained(1);
  retained.front().area_um2 = 1.0;
  const auto rejected = RejectUnavailableCheckpoint(retained, facts, {"incumbent"}, "PowerAreaRecovery");
  EXPECT_FALSE(rejected);
  EXPECT_EQ(facts.balancing_cells, (std::unordered_set<std::string>{"incumbent"}));
  EXPECT_DOUBLE_EQ(retained.front().area_um2, 1.0);

  facts.balancing_cells = {"second_trial"};
  retained.front().violations.cap = 1;
  EXPECT_EQ(RejectUnavailableCheckpoint(retained, facts, {"incumbent"}, "PowerAreaRecovery"), "unified_opt_checkpoint_unavailable:PowerAreaRecovery");
  EXPECT_EQ(facts.balancing_cells, (std::unordered_set<std::string>{"incumbent"}));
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
    root.net = "root";
    root.input = root.output = {3, 101};
    root.signal = signal(0.0);
    root.input_limit_ns = root.output_limit_ns = 0.5;
    root.output_slew = signal(0.0).electricalSlew();
    root.cap_limit_pf = 0.2;
    root.fanout_limit = 8U;
    root.edit_net = true;
  }

  auto stage(NodeId parent, int x = 3, std::size_t strength = 0U, double additional_delay = 0.0) -> NodeId
  {
    const auto id = nodes.size();
    const auto& master = masters[strength];
    double parent_input_delay = 0.0;
    if (nodes[parent].cell != nullptr) {
      parent_input_delay = nodes[parent].cell == &masters[0].liberty ? 0.1 : 0.06;
    }
    const Point<int> origin{x - 3, 100};
    Branch branch;
    branch.net = "net_" + std::to_string(id);
    branch.parent = parent;
    branch.cell = &master.liberty;
    branch.signal = signal(parent_input_delay + additional_delay);
    branch.input = origin + master.geometry.input_offset_dbu;
    branch.output = origin + master.geometry.output_offset_dbu;
    branch.placement = LocalLegalization::CellPlacement{.origin = origin, .orientation = CellOrientation::kN, .geometry = master.geometry};
    branch.pin_cap_pf = master.liberty.input_cap_pf;
    branch.cap_limit_pf = master.liberty.output_cap_limit_pf;
    branch.input_limit_ns = branch.output_limit_ns = 0.5;
    branch.output_slew = signal(0.0).electricalSlew();
    branch.fanout_limit = 8U;
    branch.generated = branch.resize = branch.move = branch.remove = branch.reconnect = branch.edit_net = true;
    nodes.push_back(std::move(branch));
    connect(parent, id);
    return id;
  }

  auto endpoint(NodeId parent, int x = 3, double cap = 0.01, double additional_delay = 0.0) -> NodeId
  {
    const auto id = nodes.size();
    const auto delay = nodes[parent].cell == &masters[0].liberty ? 0.1 : 0.06;
    Branch terminal;
    terminal.parent = parent;
    terminal.signal = signal(delay + additional_delay);
    terminal.input = {x, 101};
    terminal.pin_cap_pf = cap;
    terminal.input_limit_ns = 0.5;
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
    nodes[parent].children.push_back(child);
    nodes[parent].cap_pf += nodes[child].pin_cap_pf;
  }
};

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
    for (const auto* name : {"GOODBUF", "CAPTIGHTBUF", "CAPLOOSEBUF", "SEQ", "SEQ_HEAVY"}) {
      const auto width = std::string_view{name} == "CAPLOOSEBUF" ? "2" : std::string_view{name} == "CAPTIGHTBUF" ? "1.5" : "1";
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
    kRepairRejected,
    kRefinement
  };

  void initialize(Scenario scenario = Scenario::kSizing)
  {
    using icts_test::toolkit::io::WriteTextArtifact;
    const bool reject_batch = scenario == Scenario::kBatchRejected;
    const bool repair = scenario == Scenario::kRepairRetained || scenario == Scenario::kRepairEqualDrv || scenario == Scenario::kRepairRejected;
    const bool refine = scenario == Scenario::kRefinement;
    const bool tighten_materialized_slew = scenario != Scenario::kSizing;
    const std::vector<const char*> masters
        = repair || reject_batch ? std::vector{"GOODBUF", "CAPTIGHTBUF", "CAPLOOSEBUF"} : std::vector{"GOODBUF", "CAPLOOSEBUF"};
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
    if (scenario == Scenario::kRepairRejected) {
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
    DataManager::initInst();
    const auto status = CTSDM.input({.config_file = (_dir / "cts.json").string(), .work_dir = _dir.string()});
    ASSERT_TRUE(status.ok()) << status.message;
    if (tighten_materialized_slew) {
      // FastSTA retains the limit bound at input. Price new masters with a
      // looser editor limit to exercise materialized rejection and repair.
      CTSDM.getConfig().set_max_buf_tran(0.2);
    }
  }

  void TearDown() override
  {
    DataManager::destroyInst();
    dmInst->reset();
  }

  auto prepare(std::unique_ptr<Design>& design, ClockLayout& layout, bool split_sinks = false) -> void
  {
    design = CTSDM.cloneDesign();
    ASSERT_EQ(design->get_clocks().size(), 1U);
    auto* clock = design->get_clocks().front();
    auto* root = clock->get_clock_source_net();
    ASSERT_EQ(root->get_loads().size(), 2U);
    const auto sinks = root->get_loads();
    layout.set_design_dbu_per_um(1000);
    auto& clock_layout = layout.ensureClock(clock->get_clock_name(), clock->get_clock_net_name(), 0U);
    const auto add_net = [&](const Net& net, LayoutNetRole role) {
      layout.addNet({.clock_name = clock->get_clock_name(), .net_name = net.get_name(), .role = role, .routed_segments = {}, .flyline_segments = {}});
    };
    add_net(*root, LayoutNetRole::kClockSource);
    const auto add_buffer = [&](const std::string& name, const std::string& master, int x, const std::vector<Pin*>& loads) {
      auto* buffer = design->commitInst(std::make_unique<Inst>(name, master, InstType::kBuffer, Point<int>{x, 0}));
      buffer->set_placement_status(PlacementStatus::kPlaced);
      buffer->set_master_pin_geometry(CellOrientation::kN);
      auto* input = design->commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{x + 100, 500}, buffer));
      auto* output = design->commitPin(std::make_unique<Pin>("Y", PinType::kOut, Point<int>{x + 900, 500}, buffer));
      buffer->set_pins({input, output});
      auto* leaf = design->makeNet(name + "_leaf");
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
                                    .width_dbu = master == "CAPLOOSEBUF" ? 2000 : 1000,
                                    .height_dbu = 1000,
                                    .role = LayoutInstRole::kTopologyBuffer});
      return input;
    };
    if (split_sinks) {
      root->set_loads({add_buffer("light_buffer", "CAPLOOSEBUF", 7000, {design->findPin("sink/CLK")}),
                       add_buffer("heavy_buffer", "CAPLOOSEBUF", 11000, {design->findPin("heavy/CLK")})});
    } else {
      root->set_loads({add_buffer("buffer", "GOODBUF", 5000, sinks)});
    }
    ASSERT_TRUE(design->rebuildClockDAG());
    ASSERT_TRUE(ClockLayoutProjection::refreshNetGeometry(layout, *design).ok());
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
  EXPECT_TRUE(logContains("pass=DelayReduction, retained=0"));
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
  EXPECT_TRUE(logContains("refresh used for electrical repair"));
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
  EXPECT_TRUE(logContains("refresh used for electrical repair"));
}

TEST_F(OptimizationCheckpointTest, RejectedMaterializedRepairDiscardsItsSizingEdits)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kRepairRejected));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  const auto* incumbent = design.get();
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  EXPECT_FALSE(summary.success);
  EXPECT_EQ(summary.reason, "unified_opt_materialized_drv_unresolved");
  EXPECT_EQ(design.get(), incumbent);
  EXPECT_EQ(summary.accepted_edit_count, 0U);
  EXPECT_EQ(summary.accepted_sizing_edit_count, std::nullopt);
  EXPECT_TRUE(logContains("pass=DelayReduction, retained=0, buffer_count=1, area_um2=2"));
}

TEST_F(OptimizationCheckpointTest, CountsOnlySizingEditsConfirmedAfterRefinementRejection)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kRefinement));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout, true));
  const auto summary = OptimizeClockTree(CTSDM, design, layout, true);
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(design->findInst("light_buffer")->get_cell_master(), "GOODBUF");
  EXPECT_EQ(design->findInst("heavy_buffer")->get_cell_master(), "CAPLOOSEBUF");
  EXPECT_EQ(summary.accepted_edit_count, 3U);  // One confirmed resize and two polish moves.
  EXPECT_EQ(summary.accepted_sizing_edit_count, 1U);
  EXPECT_TRUE(logContains("retry=1, initial_edits=2, excluded_culprits=1, remaining_edits=1, replayed_edits=1, confirmed_edits=1, retained=1"));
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
  const auto driver = std::ranges::find(measured.branches, std::string{"middle"}, &Branch::net);
  ASSERT_NE(driver, measured.branches.end());
  const TimingValues worst{0.09, 0.04, 0.09, 0.04};
  for (std::size_t state = 0; state < worst.size(); ++state) {
    EXPECT_NEAR(driver->output_slew.values[state], worst[state], kTolerance);
  }
  const auto stage = static_cast<NodeId>(driver - measured.branches.begin());
  EXPECT_EQ(measured.violations.violating_nodes, (std::vector{stage}));
  for (const auto* pin : {&next_a, &near_sink}) {
    const auto load = std::ranges::find(measured.branches, Design::getPinFullName(pin), &Branch::input_pin);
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
  EXPECT_EQ(tree.nodes()[stage].cell, &facts.masters[1].liberty);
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
  const auto driver = std::ranges::find(measured.branches, std::string{"leaf"}, &Branch::net);
  ASSERT_NE(driver, measured.branches.end());
  const auto stage = static_cast<NodeId>(driver - measured.branches.begin());
  ASSERT_EQ(driver->children.size(), 1U);
  const auto terminal = driver->children.front();
  EXPECT_DOUBLE_EQ(driver->outputLimitNs(false), loose_limit);
  EXPECT_DOUBLE_EQ(driver->outputLimitNs(true), fall_limit);
  EXPECT_EQ(driver->output_slew.valid, 15U);
  EXPECT_NEAR(driver->output_slew.values[2], 0.04, kTolerance);
  EXPECT_NEAR(driver->output_slew.values[3], 0.08, kTolerance);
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
  EXPECT_EQ(tree.nodes()[stage].cell, &facts.masters[1].liberty);
  EXPECT_LE(tree.utilization(stage, false), 1.0);
  EXPECT_NEAR(tree.nodes()[stage].output_slew.values[3], 0.04, kTolerance);
  EXPECT_NEAR(tree.nodes()[terminal].signal.electricalSlew().values[3], 0.04, 0.001);
  for (std::size_t state = 0; state < driver->signal.slew.size(); ++state) {
    EXPECT_NEAR(tree.nodes()[stage].signal.slew[state], driver->signal.slew[state], kTolerance);
    EXPECT_NEAR(tree.nodes()[stage].signal.arrival[state], driver->signal.arrival[state], kTolerance);
  }

  const auto mixed = std::ranges::find(measured.branches, std::string{"selected"}, &Branch::net);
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
  const auto preserved = std::ranges::find(single->branches, std::string{"selected"}, &Branch::net);
  ASSERT_NE(preserved, single->branches.end());
  ASSERT_NE(preserved->cell, nullptr);
  EXPECT_EQ(preserved->cell->timing_arcs.size(), 2U);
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
  const auto gate = std::ranges::find(over->branches, std::string{"selected"}, &Branch::net);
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
  fixture.nodes[endpoint].receiver_cell = &receiver;
  const icts::ClockLoad load{.access_geom = {.point = fixture.nodes[endpoint].input}, .pin_cap_pf = fixture.nodes[endpoint].pin_cap_pf};
  const auto route = fixture.routing.measure(fixture.nodes[driver].output, std::span(&load, 1U));
  ASSERT_TRUE(route);
  const auto original = FastStaDmpCeff::calcInputPortDelaySlew(0.05, route->elmore_ns[0], FastStaTransition::kRise, &receiver);
  fixture.nodes[endpoint].signal.arrival.fill(0.10 + original.wire_delay_ns);
  fixture.nodes[endpoint].signal.slew.fill(original.load_slew_ns);
  fixture.nodes[endpoint].input_limit_ns = 0.07;
  ClockTreeModel rejected(fixture.environment, fixture.nodes);
  EXPECT_FALSE(rejected.resize(driver, candidate, Objective::kCriticalDelay));

  fixture.nodes[endpoint].input_limit_ns = 0.15;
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
  EXPECT_EQ(tree.nodes()[resized].cell, &fixture.masters[1].liberty);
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
  EXPECT_EQ(both.nodes()[resized].cell, &fixture.masters[1].liberty);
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
  EXPECT_EQ(tree.nodes()[left].cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[right].cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 2U);
  EXPECT_LT(tree.window().latest(), before);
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
  EXPECT_EQ(tree.nodes()[left].cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[right].cell, &fixture.masters[0].liberty);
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
  fixture.nodes[0].cap_limit_pf = 0.04;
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
  EXPECT_EQ(tree.nodes()[left].cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[right].cell, &fixture.masters[0].liberty);
}

TEST(UnifiedOpt, OrientationPolishCountsOnlyPhysicalEdits)
{
  TreeFixture fixture(0.0, 0.001);
  auto rows = placement();
  rows.rows.front().orientation = CellOrientation::kFN;
  fixture.environment.placement = LocalLegalization::prepareCellEnvironment(rows);
  fixture.nodes[0].output = {103, 101};
  const auto stage = fixture.stage(0U, 83);
  fixture.endpoint(stage, 63);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.trackSizingEdits();
  const auto origin = tree.nodes()[stage].placement->origin;

  ASSERT_TRUE(tree.move(stage, {81, 101}, CellOrientation::kFN, Objective::kPolish));

  EXPECT_EQ(tree.nodes()[stage].placement->origin, origin);
  EXPECT_EQ(tree.nodes()[stage].placement->orientation, CellOrientation::kFN);
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 0U);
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

  ASSERT_TRUE(tree.move(stage, {1023, 101}, std::nullopt, Objective::kCriticalDelay));
  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_EQ(tree.sizingEdits(), 0U);
  EXPECT_DOUBLE_EQ(tree.area(), area);
  EXPECT_LT(tree.window().latest(), before.latest());
}

TEST(UnifiedOpt, CutContinuesBelowBalancingStage)
{
  TreeFixture fixture;
  fixture.masters[1].liberty.area_um2 = 2.5;
  const auto balancing = fixture.stage(0U);
  fixture.nodes[balancing].balancing = true;
  const auto child = fixture.stage(balancing, 23);
  fixture.endpoint(child, 23);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  ASSERT_TRUE(tree.canResize(balancing, fixture.masters[1]));

  tree.strengthenDelayCuts();
  EXPECT_EQ(tree.nodes()[balancing].cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.nodes()[child].cell, &fixture.masters[1].liberty);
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
  EXPECT_EQ(tree.nodes()[blocked].cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[editable].cell, &fixture.masters[1].liberty);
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
  const auto fork = fixture.stage(unary);
  const auto critical = fixture.stage(fork);
  const auto other = fixture.stage(fork);
  fixture.endpoint(critical);
  fixture.endpoint(other, 3, 0.01, -0.02);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  OptimizeClockDelay(tree);
  EXPECT_FALSE(tree.nodes()[unary].active);
  EXPECT_FALSE(tree.nodes()[fork].active);
  EXPECT_EQ(tree.nodes()[critical].cell->cell_master, "strong");
  EXPECT_TRUE(tree.nodes()[critical].active);
  EXPECT_TRUE(tree.leaf(critical));
  EXPECT_LT(tree.window().latest(), before - 0.19);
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
  EXPECT_EQ(tree.nodes()[strong].cell->cell_master, "weak");
  EXPECT_FALSE(tree.nodes()[strong].active && tree.nodes()[opposite].active);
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
  fixture.nodes[first].cap_limit_pf = fixture.nodes[second].cap_limit_pf = 0.14;

  ClockTreeModel control(fixture.environment, fixture.nodes);
  RecoverClockArea(control);
  ASSERT_NE(control.nodes()[first].active, control.nodes()[second].active);
  const auto retained = control.nodes()[first].active ? first : second;
  const double margin = fixture.nodes[retained].cap_limit_pf;
  EXPECT_LT(control.nodes()[retained].cap_pf, margin);

  fixture.environment.routing = &coupled;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  for (const auto trunk : {first, second}) {
    ASSERT_GT(tree.window().latest() - tree.window(trunk).latest(), tree.environment().target_ns);
    ASSERT_LT(tree.nodes()[trunk].timing_cap_pf, margin);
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
  fixture.nodes[receiver].input_limit_ns = margins->robust_slew_limit_ns;
  fixture.nodes[risky].output_slew.values.fill(0.25);
  const auto with_headroom = fixture.stage(0U);
  fixture.endpoint(with_headroom, 3, 0.12, -0.1);
  fixture.nodes[with_headroom].output_slew.values.fill(0.25);
  const auto early_floor = fixture.stage(0U);
  fixture.endpoint(early_floor, 3, 0.01, -0.15);
  const auto late = fixture.stage(0U);
  fixture.nodes[late].resize = false;
  fixture.endpoint(late, 3, 0.01, 0.075);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  EXPECT_GT(tree.utilization(risky), 1.0);
  EXPECT_LT(tree.nodes()[risky].cap_pf, tree.nodes()[risky].cap_limit_pf);
  EXPECT_GT(tree.window().latest() - tree.window(risky).latest(), fixture.environment.target_ns);
  const auto latest = tree.window().latest();
  EXPECT_GT(latest - tree.window(with_headroom).latest(), tree.lateOutputSlew(with_headroom) - margins->robust_slew_limit_ns);
  OptimizeClockDelay(tree);
  EXPECT_LE(tree.window().latest(), latest + kTimingEpsilonNs);
  EXPECT_LE(tree.lateOutputSlew(with_headroom), margins->robust_slew_limit_ns);
  EXPECT_EQ(tree.nodes()[risky].cell->cell_master, "strong");
  EXPECT_LE(tree.nodes()[risky].output_slew.values[2], margins->robust_slew_limit_ns);
  EXPECT_FALSE(tree.resize(risky, fixture.masters.front(), Objective::kDownsize));
  RecoverClockArea(tree);
  EXPECT_EQ(tree.nodes()[risky].cell->cell_master, "strong");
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
  fixture.nodes[focus].cap_pf = 0.092;
  fixture.nodes[focus].output_slew.values.fill(0.214);
  const auto late = fixture.stage(0U, 43);
  fixture.endpoint(late, 43, 0.01, 0.2);
  const auto before_count = fixture.nodes.size();

  ClockTreeModel movable(fixture.environment, fixture.nodes);
  const auto original_slew = movable.lateOutputSlew(focus);
  const auto original_area = movable.area();
  const auto original_output = movable.nodes()[focus].output;
  EXPECT_GT(original_slew, fixture.environment.robust_slew_limit_ns);
  EXPECT_LE(movable.utilization(focus, false), 1.0);
  OptimizeClockDelay(movable);
  EXPECT_NE(movable.nodes()[focus].output, original_output);
  EXPECT_LT(movable.lateOutputSlew(focus), original_slew);
  EXPECT_EQ(movable.nodes().size(), before_count);
  EXPECT_DOUBLE_EQ(movable.area(), original_area);

  fixture.nodes[focus].move = false;
  ClockTreeModel splittable(fixture.environment, fixture.nodes);
  splittable.trackSizingEdits();
  ASSERT_TRUE(splittable.splitLeaf(focus, std::span(&far, 1U), {7203, 101}, Objective::kSlewMargin));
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
    fixture.nodes[focus].cap_pf = 0.092;
    fixture.nodes[focus].output_slew.values.fill(0.214);
    const auto late = fixture.stage(0U, 43);
    fixture.endpoint(late, 43, 0.01, 0.2);
    fixture.nodes[late].resize = false;
    const auto count = fixture.nodes.size();
    const auto original_output = fixture.nodes[focus].output;

    ClockTreeModel movable(fixture.environment, fixture.nodes);
    ASSERT_GT(movable.lateOutputSlew(focus), ceiling);
    ASSERT_LE(movable.utilization(focus, false), 1.0);
    ASSERT_TRUE(movable.move(focus, {7203, 101}, std::nullopt, Objective::kSlewMargin));

    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    OptimizeClockDelay(tree);
    const auto& expected = fixture.masters[ceiling == 0.16 ? 2U : 3U].liberty;
    EXPECT_EQ(tree.nodes()[focus].cell, &expected);
    EXPECT_EQ(tree.nodes()[focus].output, original_output);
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
  EXPECT_EQ(tree.nodes()[early].cell, &fixture.masters[1].liberty);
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
  fixture.nodes[loaded].cap_pf = 0.05;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));

  EXPECT_FALSE(tree.resize(loaded, fixture.masters.front(), Objective::kDownsize));
  EXPECT_EQ(tree.nodes()[loaded].cell, &fixture.masters[1].liberty);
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
  fixture.nodes[weak_wire].cap_pf = 0.05;
  const auto strong_wire = fixture.stage(0U, 23, 1U);
  fixture.endpoint(strong_wire, 2023, 0.01, 0.195);
  fixture.nodes[strong_wire].cap_pf = 0.03;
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
    EXPECT_EQ(candidate.nodes()[weak_wire].cell, &fixture.masters[2].liberty);
    EXPECT_EQ(candidate.nodes()[strong_wire].cell, &fixture.masters[1].liberty);
    EXPECT_EQ(candidate.nodes()[weak_pin].cell, &fixture.masters[0].liberty);
    EXPECT_EQ(candidate.nodes()[funding].cell, &fixture.masters[0].liberty);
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
  const auto sink = fixture.endpoint(driver, fixture.nodes[driver].output.get_x() + wire_length_um * dbu_per_um);
  fixture.nodes[driver].cap_pf = fixture.nodes[sink].pin_cap_pf + wire_length_um * wire_cap_per_um;

  const ClockTreeModel baseline(fixture.environment, fixture.nodes);
  ASSERT_FALSE(ExceedsSkewTarget(baseline.window(), fixture.environment.target_ns));
  const auto before = baseline.couplingResponse(driver, weak);
  if (!before) {
    FAIL() << "Coupling response unavailable";
  }
  ASSERT_GT(before->delay_penalty_ns, kTimingEpsilonNs);

  ClockTreeModel without_allowance(fixture.environment, fixture.nodes, baseline.area());
  EXPECT_EQ(RecoverCouplingMargin(without_allowance).sensitivity_upsizes, 0U);
  EXPECT_EQ(without_allowance.nodes()[driver].cell, &weak);
  EXPECT_DOUBLE_EQ(without_allowance.area(), baseline.area());

  const double area_ceiling = baseline.area() + (strong.area_um2 - weak.area_um2);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes), area_ceiling);
  const auto sizing = RecoverCouplingMargin(tree);
  EXPECT_EQ(sizing.sensitivity_upsizes, 1U);
  EXPECT_GT(sizing.sensitivity_reduced_ns, kTimingEpsilonNs);
  EXPECT_EQ(tree.nodes()[driver].cell, &strong);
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
    fixture.nodes[threat].cap_pf = 0.03;
    const auto higher_efficiency = fixture.stage(0U, 23);
    fixture.endpoint(higher_efficiency, 4023, 0.01, both_threaten ? 0.12 : 0.09);
    fixture.nodes[higher_efficiency].cap_pf = 0.05;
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
    EXPECT_EQ(candidate.nodes()[threat].cell, &fixture.masters[both_threaten ? 0U : 1U].liberty);
    EXPECT_EQ(candidate.nodes()[higher_efficiency].cell, &fixture.masters[both_threaten ? 1U : 0U].liberty);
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
  EXPECT_EQ(ordinary.nodes()[threat].cell, &fixture.masters[0].liberty);
  fixture.nodes[latest_sink].signal.arrival[2] -= 0.06;

  const ClockTreeModel uncapped(fixture.environment, fixture.nodes);
  fixture.nodes[parent].cap_limit_pf = uncapped.nodes()[parent].timing_cap_pf;
  ClockTreeModel capped(fixture.environment, std::move(fixture.nodes));
  EXPECT_FALSE(capped.resize(threat, fixture.masters[1], Objective::kLoadedSlewMargin));
  EXPECT_EQ(capped.nodes()[threat].cell, &fixture.masters[0].liberty);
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
  EXPECT_EQ(tree.nodes()[early].cell->cell_master, "weak");
  EXPECT_EQ(tree.nodes()[near_critical].cell->cell_master, "strong");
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
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  tree.trackSizingEdits();
  const auto before = tree.window().latest();
  EXPECT_TRUE(tree.move(fork, {4003, 101}, std::nullopt, Objective::kBalance));
  ASSERT_TRUE(tree.reparent(child, 0U));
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
    boundary.cell = &master;
    boundary.clock_gate = true;
    boundary.generated = boundary.resize = boundary.move = boundary.remove = boundary.reconnect = false;
    boundary.placement.reset();
    boundary.edit_net = crosses_gate;
    if (crosses_gate) {
      boundary.cap_limit_pf = 0.018;
    }

    ClockTreeModel tree(fixture.environment, fixture.nodes);
    if (crosses_gate) {
      EXPECT_GT(tree.nodes()[fork].cap_pf, tree.nodes()[fork].cap_limit_pf);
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
  EXPECT_LT(uncapped.nodes()[upstream].timing_cap_pf, uncapped.nodes()[upstream].cap_limit_pf);
  EXPECT_LT(uncapped.lateOutputSlew(upstream), fixture.environment.slew_limit_ns);

  auto guarded_environment = fixture.environment;
  guarded_environment.robust_slew_limit_ns = robust;
  ClockTreeModel guarded(guarded_environment, fixture.nodes);
  ASSERT_LT(guarded.lateOutputSlew(upstream), robust);
  EXPECT_FALSE(guarded.move(fork, trial_site, std::nullopt, Objective::kBalance));
  EXPECT_EQ(guarded.nodes()[fork].output, fixture.nodes[fork].output);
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
  EXPECT_EQ(tree.nodes()[slack].cell, &fixture.masters[0].liberty);
  EXPECT_EQ(tree.window().latest(), before.latest());
  EXPECT_EQ(tree.area(), area);
  EXPECT_FALSE(tree.changed());
}

TEST(UnifiedOpt, DelayReductionUpsizesFallCriticalBranchWithLaterRiseArrival)
{
  TreeFixture fixture;
  auto source = makeMaster("source", 5.0, 0.0);
  std::ranges::fill(source.liberty.timing_arc.delay_tables.front().values, 0.7);
  fixture.nodes.front().cell = &source.liberty;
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
  EXPECT_EQ(tree.nodes()[fall].cell, &fixture.masters[1].liberty);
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
  fixture.nodes[trunk].cap_limit_pf = 0.04;
  fixture.nodes[trunk].cap_pf = 0.038;
  fixture.nodes[trunk].remove = fixture.nodes[trunk].resize = fixture.nodes[trunk].move = false;
  fixture.nodes[early].pin_cap_pf = 0.028;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  OptimizeClockDelay(tree);
  EXPECT_LE(tree.nodes()[trunk].cap_pf, tree.nodes()[trunk].cap_limit_pf);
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
  fixture.nodes[trunk].cap_limit_pf = 0.08;
  fixture.nodes[trunk].cap_pf = 0.032;
  fixture.nodes[trunk].remove = fixture.nodes[trunk].resize = fixture.nodes[trunk].move = false;
  // Exercise critical-load reparenting when the margin pass cannot add a stage.
  const double area = ClockTreeModel(fixture.environment, fixture.nodes).area();
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes), area);
  const double margin = tree.nodes()[trunk].cap_limit_pf;
  const double before = tree.window().latest();

  ASSERT_LT(tree.nodes()[trunk].cap_pf, margin);
  ASSERT_GT(tree.nodes()[trunk].timing_cap_pf, margin);
  ASSERT_NEAR(tree.window(trunk).latest(), before, kTolerance);
  OptimizeClockDelay(tree);
  EXPECT_EQ(tree.nodes()[early].parent, 0U);
  EXPECT_EQ(tree.nodes()[late].parent, trunk);
  EXPECT_LT(tree.nodes()[trunk].timing_cap_pf, margin);
  EXPECT_LE(tree.window().latest(), before);
}

TEST(UnifiedOpt, DelayReductionLeavesLegalCoupledCapOnNoncriticalStage)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.00015, .timing_capacitance_per_um_pf = 0.0008}, {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  const auto loaded = fixture.stage(0U);
  fixture.endpoint(loaded, 10003, 0.01);
  fixture.nodes[loaded].cap_pf = 0.025;
  fixture.nodes[loaded].cap_limit_pf = 0.095;
  const auto late = fixture.stage(0U, 3, 0U, 0.3);
  fixture.endpoint(late, 3);
  fixture.nodes[late].remove = fixture.nodes[late].resize = fixture.nodes[late].move = false;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window().latest();
  const auto margin = tree.nodes()[loaded].cap_limit_pf;
  ASSERT_GT(before - tree.window(loaded).latest(), tree.environment().target_ns);
  ASSERT_LT(tree.nodes()[loaded].cap_pf, margin);
  ASSERT_LE(tree.nodes()[loaded].timing_cap_pf, margin);

  OptimizeClockDelay(tree);

  EXPECT_EQ(tree.nodes()[loaded].cell, &fixture.masters.front().liberty);
  EXPECT_LE(tree.nodes()[loaded].timing_cap_pf, margin);
  EXPECT_NEAR(tree.window().latest(), before, kTolerance);
}

TEST(UnifiedOpt, CoupledLoadPreservesMaterializedDetourCapacitance)
{
  const icts::RouteEstimator routing({.dbu_per_um = 100, .capacitance_per_um_pf = 0.00015, .timing_capacitance_per_um_pf = 0.0008}, {});
  TreeFixture fixture;
  fixture.environment.routing = &routing;
  const auto trunk = fixture.stage(0U);
  fixture.endpoint(trunk, 10003, 0.01);
  fixture.nodes[trunk].cap_pf = 0.025;
  const ClockTreeModel direct(fixture.environment, fixture.nodes);
  constexpr double detour_cap = 0.02;
  fixture.nodes[trunk].cap_pf += detour_cap;
  const ClockTreeModel detoured(fixture.environment, std::move(fixture.nodes));

  ASSERT_GT(direct.nodes()[trunk].timing_cap_pf, direct.nodes()[trunk].cap_pf);
  EXPECT_NEAR(detoured.nodes()[trunk].timing_cap_pf, direct.nodes()[trunk].timing_cap_pf + detour_cap, kTolerance);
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
  ASSERT_GT(tree.nodes()[overloaded].cap_pf, tree.nodes()[overloaded].cap_limit_pf);
  OptimizeClockDelay(tree);
  EXPECT_GT(tree.edits(), 0U);
  for (const auto id : tree.stageIds()) {
    EXPECT_LE(tree.nodes()[id].cap_pf, tree.nodes()[id].cap_limit_pf) << id;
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
  EXPECT_EQ(shared.window.leaf_stages, 2U);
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

  EXPECT_EQ(tree.nodes()[early].cell, &fixture.masters.front().liberty);
  EXPECT_EQ(tree.nodes().size(), fixture.nodes.size());
  EXPECT_LT(tree.area(), area);
  EXPECT_LE(tree.window().skew(), fixture.environment.target_ns);
  EXPECT_EQ(tree.window().max, before.max);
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
      fixture.nodes[receiver].input_limit_ns = 0.09;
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
      EXPECT_LT(tree.nodes()[early].cap_pf, tree.nodes()[early].timing_cap_pf);
      EXPECT_EQ(tree.window().max, before.max);
    } else {
      EXPECT_EQ(tree.nodes()[early].cell, &fixture.masters[1].liberty);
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
    EXPECT_EQ(tree.nodes()[early].cell, &fixture.masters.front().liberty);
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
                               : AcceptAreaRecovery(original, reduced, before.latest()));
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
        fixture.nodes[early].output_slew.values.fill(measured_slew);
        fixture.nodes[receiver].signal.slew.fill(measured_slew);
        const double old_modeled_slew = worsens ? 0.15 : measured_slew;
        for (auto& table : fixture.masters[1].liberty.timing_arc.slew_tables) {
          std::ranges::fill(table.values, old_modeled_slew);
        }
        if (case_name == "pin_limit") {
          fixture.nodes[receiver].input_limit_ns = 0.15;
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
        EXPECT_EQ(tree.nodes()[early].cell, &fixture.masters[1].liberty);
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
    fixture.nodes.front().cell = &source;
    const auto regional = fixture.stage(0U, 23, 1U);
    fixture.nodes[regional].pin_cap_pf -= pin_cap_delta;
    fixture.nodes.front().cap_pf -= pin_cap_delta;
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
    fixture.nodes[late].output_slew.values.fill(0.25 + fixture.nodes[late].signal.slew[2] / 10.0);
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
      EXPECT_EQ(pad.children, std::vector{regional});
      EXPECT_EQ(pad.window.leaf_stages, 2U);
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

  fixture.nodes[trunk].timing_cap_pf = 0.085;
  fixture.nodes[exposed].timing_cap_pf = 0.085;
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
    const auto measured = routing.measure(fixture.nodes[stage].output, load);
    if (!measured) {
      FAIL() << "Spatial route is unavailable";
    }
    fixture.nodes[stage].cap_pf = measured->physical_load_pf;
    fixture.nodes[stage].timing_cap_pf = measured->timing_load_pf;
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
  EXPECT_DOUBLE_EQ(projected.branch_windows[sparse].latest(), tree.window(sparse).latest());
  EXPECT_DOUBLE_EQ(projected.branch_windows[dense].latest(), tree.window(dense).latest());
  EXPECT_DOUBLE_EQ(projected.clock.latest(), tree.window().latest());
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
    const std::array loads{icts::ClockLoad{.access_geom = {.point = fixture.nodes[sink].input}, .pin_cap_pf = fixture.nodes[sink].pin_cap_pf}};
    const auto route = routing.measure(fixture.nodes[driver].output, loads);
    if (!route) {
      FAIL() << "Missing stage route";
    }
    fixture.nodes[driver].cap_pf = route->physical_load_pf;
    fixture.nodes[driver].timing_cap_pf = route->timing_load_pf;
    // The two smaller-master models have identical delay at the measured load.
    const double unloaded = 0.06 - slope * route->timing_load_pf;
    for (auto& table : fixture.masters.front().liberty.timing_arc.delay_tables) {
      table.values = {unloaded, unloaded + 0.2 * slope, unloaded, unloaded + 0.2 * slope};
    }
    ClockTreeModel tree(fixture.environment, fixture.nodes);
    EXPECT_EQ(tree.resize(driver, fixture.masters.front(), Objective::kFinalDownsize), slope == 0.0);
  }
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
  fixture.nodes[trunk].timing_cap_pf = 0.145;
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
      fixture.nodes[id].cap_pf = 0.02;
      fixture.nodes[id].timing_cap_pf = has_switching_window ? 0.07 : 0.02;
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
        EXPECT_EQ(tree.nodes()[parent].window.endpoints, 2U);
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
    node.input_limit_ns = node.output_limit_ns = fixture.environment.slew_limit_ns;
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
  EXPECT_EQ(tree.nodes()[early].cell, &fixture.masters[1].liberty);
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
    EXPECT_EQ(pad.cell->cell_master, weak_slew > fixture.environment.robust_slew_limit_ns ? "strong" : "weak");
    EXPECT_LE(pad.output_slew.values[2], fixture.environment.robust_slew_limit_ns);
  }
}

TEST(UnifiedOpt, SharedPaddingTriesAQualifiedMasterBelowTheCostOfSplitting)
{
  TreeFixture fixture;
  fixture.environment.min_stage_delay_ns = 0.03;
  const std::array early{fixture.stage(0U), fixture.stage(0U)};
  for (const auto child : early) {
    fixture.endpoint(fixture.stage(child), 3, 0.01, -0.10);
    fixture.endpoint(fixture.stage(child));
  }
  const auto late = fixture.stage(0U);
  fixture.endpoint(late, 3, 0.01, 0.17);
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto area = tree.area();
  const auto split_area = 2.0 * fixture.masters.front().liberty.area_um2;
  EXPECT_FALSE(tree.insert(0U, std::span(early).first(1), {3, 101}, Objective::kPadding, area + split_area));
  ASSERT_TRUE(tree.insert(0U, early, {3, 101}, Objective::kPadding, area + split_area));
  const auto pad = tree.nodes()[early.front()].parent;
  EXPECT_EQ(pad, tree.nodes()[early.back()].parent);
  EXPECT_EQ(tree.nodes()[pad].cell, &fixture.masters[1].liberty);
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
  EXPECT_EQ(tree.nodes()[pad].children, (std::vector{left, right}));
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
  EXPECT_EQ(tree.nodes()[left].children, (std::vector<NodeId>{early.at(0), early.at(1)}));
  EXPECT_EQ(tree.nodes()[right].children, (std::vector<NodeId>{early.at(2), early.at(3)}));
  EXPECT_LE(tree.nodes()[left].cap_pf, tree.nodes()[left].cap_limit_pf);
  EXPECT_LE(tree.nodes()[right].cap_pf, tree.nodes()[right].cap_limit_pf);
  EXPECT_NEAR(tree.area(), area + 4.0, kTolerance);
}

TEST(UnifiedOpt, RollsBackWorseFigureOfMeritEvenIfPaddingMeetsTarget)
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
  EXPECT_EQ(capped.edits(), 0U);
  EXPECT_DOUBLE_EQ(fom(capped), before);
  EXPECT_EQ(uncapped.edits(), 0U);
  EXPECT_DOUBLE_EQ(fom(uncapped), before);

  fixture.environment.target_ns = 0.06;
  ClockTreeModel reachable(fixture.environment, std::move(fixture.nodes));
  auto trial = reachable;
  ASSERT_TRUE(trial.insert(0U, group, {23, 101}, Objective::kPadding, infinite));
  EXPECT_LE(trial.window().skew(), fixture.environment.target_ns);
  EXPECT_GT(fom(trial), before);
  BalanceClockSkew(reachable, infinite);
  EXPECT_EQ(reachable.edits(), 0U);
  EXPECT_GT(reachable.window().skew(), fixture.environment.target_ns);
  EXPECT_DOUBLE_EQ(fom(reachable), before);
}

TEST(UnifiedOpt, KeepsImprovingPadAndRollsBackTailThatWouldMeetTarget)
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

  EXPECT_EQ(tree.edits(), 1U);
  EXPECT_GT(tree.window().skew(), fixture.environment.target_ns);
  EXPECT_NEAR(fom(tree), one_pad_fom, kTolerance);
}

TEST(UnifiedOpt, SingleLeafPaddingMustPayForItsArea)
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

    EXPECT_EQ(tree.edits(), improves_fom ? 1U : 0U);
    EXPECT_NEAR(fom(tree), std::min(before_fom, pad_fom), kTolerance);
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

  EXPECT_EQ(tree.edits(), 2U);
  EXPECT_TRUE(tree.nodes()[tree.nodes()[isolated].parent].balancing);
  EXPECT_TRUE(tree.nodes()[tree.nodes()[shared].parent].balancing);
  EXPECT_GT(tree.window().skew(), fixture.environment.target_ns);
  EXPECT_NEAR(fom(tree), retained_fom, kTolerance);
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
    const auto parent_pose = tree.nodes()[parent].placement;
    if (!parent_pose) {
      FAIL() << "Expected a placed parent";
    }
    if (receiver == 23) {
      auto coincident = tree;
      ASSERT_TRUE(coincident.insert(parent, children, {receiver, 101}, Objective::kPadding, std::numeric_limits<double>::infinity()));
      const auto pose = coincident.nodes().back().placement;
      if (!pose) {
        FAIL() << "Expected a placed pad";
      }
      EXPECT_EQ(pose->origin, parent_pose->origin);
    }
    BalanceClockSkew(tree, std::numeric_limits<double>::infinity());
    if (receiver == 23) {
      EXPECT_EQ(tree.nodes().size(), size);
    } else {
      ASSERT_EQ(tree.nodes().size(), size + 1U);
      const auto& pad = tree.nodes().back();
      EXPECT_TRUE(pad.balancing);
      EXPECT_EQ(pad.parent, parent);
      if (!pad.placement) {
        FAIL() << "Expected a placed pad";
      }
      EXPECT_NE(pad.placement->origin, parent_pose->origin);
      EXPECT_NE(pad.input, tree.nodes()[parent].output);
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
  const auto pad_b = fixture.stage(0U);
  const auto leaf_a = fixture.stage(pad_a);
  const auto leaf_b = fixture.stage(pad_b);
  fixture.endpoint(leaf_a);
  fixture.endpoint(leaf_b);
  fixture.nodes[pad_a].balancing = fixture.nodes[pad_b].balancing = true;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto before = tree.window();
  RefineClockTree(tree);
  EXPECT_FALSE(tree.nodes()[pad_b].active);
  EXPECT_EQ(tree.nodes()[pad_a].children.size(), 2U);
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
    const auto x = fixture.nodes[pad].output.get_x();
    fixture.endpoint(fixture.stage(pad, x), x);
  }
  ClockTreeModel tree(fixture.environment, fixture.nodes);
  tree.captureEdits();
  const auto area = tree.area();

  RefineClockTree(tree);

  EXPECT_TRUE(tree.nodes()[far].active);
  EXPECT_TRUE(tree.nodes()[keeper].active);
  EXPECT_FALSE(tree.nodes()[donor].active);
  EXPECT_EQ(tree.nodes()[keeper].cell, &fixture.masters[1].liberty);
  EXPECT_NEAR(area - tree.area(), 2.0 * fixture.masters[0].liberty.area_um2 - fixture.masters[1].liberty.area_um2, kTolerance);
  const auto saved_edits = tree.takeCapturedEdits();
  ASSERT_EQ(saved_edits.size(), 1U);
  EXPECT_EQ(saved_edits.front().kind, EditKind::kMerge);

  ClockTreeModel replay(fixture.environment, std::move(fixture.nodes));
  ASSERT_TRUE(replay.replayEdit(saved_edits.front(), nullptr));
  EXPECT_EQ(replay.nodes()[keeper].children, tree.nodes()[keeper].children);
  EXPECT_EQ(replay.nodes()[keeper].cell, tree.nodes()[keeper].cell);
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
      std::ranges::transform(branch.children, branch.children.begin(), reverse_id);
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
    EXPECT_EQ(replay.nodes()[untouched].children, (std::vector{untouched_child}));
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
      fixture.nodes[port].cell = &fixture.masters.front().liberty;
    }
    const auto adjacent_wire = [&](const ClockTreeModel& tree) -> double {
      const auto& nodes = tree.nodes();
      return icts::ManhattanDbu(nodes[port].output, nodes[root].input) + icts::ManhattanDbu(nodes[root].output, nodes[sink].input);
    };
    const auto port_cap = [](const ClockTreeModel& tree) -> double {
      const auto& source = tree.nodes()[port];
      return std::max(source.cap_pf, source.timing_cap_pf);
    };
    const ClockTreeModel baseline(fixture.environment, fixture.nodes);
    ClockTreeModel tree(fixture.environment, fixture.nodes, baseline.area());
    tree.captureEdits();
    tree.trackSizingEdits();

    if (!liberty_driven) {
      ASSERT_TRUE(tree.scoreSourceLoadMove(root, baseline.nodes()[sibling].output));
      EXPECT_EQ(tree.edits(), 0U);
      EXPECT_EQ(tree.sizingEdits(), 0U);
    }

    RefineClockTree(tree);

    const auto edits = tree.takeCapturedEdits();
    if (liberty_driven) {
      const auto anchor = baseline.nodes()[sibling].output;
      EXPECT_FALSE(tree.move(root, anchor, std::nullopt, Objective::kSourceLoad));
      EXPECT_EQ(tree.nodes()[root].output, baseline.nodes()[root].output);
      EXPECT_DOUBLE_EQ(port_cap(tree), port_cap(baseline));
    } else {
      EXPECT_TRUE(
          std::ranges::any_of(edits, [&](const ClockTreeEdit& edit) -> bool { return edit.target == root && edit.objective == Objective::kSourceLoad; }));
      EXPECT_LT(tree.nodes()[root].output.get_x(), baseline.nodes()[root].output.get_x());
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
    fixture.nodes[id].cap_pf = fixture.nodes[id].timing_cap_pf = 0.01 + wire_length * 0.001 / 100.0;
    fixture.nodes[id].output_slew.values.fill(slew);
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
    EXPECT_EQ(no_allowance.nodes()[id].cell, &fixture.masters[0].liberty);
    EXPECT_EQ(tree.nodes()[id].cell, &fixture.masters[0].liberty);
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
      fixture.nodes[0U].cap_limit_pf = 0.02;
    } else if (rejected_rule == 1) {
      fixture.nodes[0U].fanout_limit = 1U;
    } else {
      fixture.nodes[first].input_limit_ns = 0.05;
    }
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    const auto before = tree.window();
    EXPECT_FALSE(tree.bypass(trunk)) << rejected_rule;
    EXPECT_EQ(tree.nodes()[trunk].children, (std::vector<NodeId>{first, second}));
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
  EXPECT_TRUE(AcceptAreaRecovery(before, after, 0.40));
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.395));
  after.violations.slew = 1U;
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.40));
  after.violations.slew = 0U;
  after.endpoints.min[3] = 0.20;
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.40));
  after.endpoints.min[3] = 0.225;
  after.area_um2 = before.area_um2;
  EXPECT_FALSE(AcceptAreaRecovery(before, after, 0.40));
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
  EXPECT_EQ(tree.nodes()[critical].cell, &fixture.masters[1].liberty);
  EXPECT_EQ(tree.nodes()[early].cell, &fixture.masters[1].liberty);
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
  EXPECT_EQ(bounded.nodes()[critical].cell, &fixture.masters[0].liberty);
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
    EXPECT_EQ(tree.nodes()[keeper].cell, &fixture.masters[1].liberty);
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
    EXPECT_EQ(replay.nodes()[keeper].cell, tree.nodes()[keeper].cell);
    EXPECT_EQ(replay.nodes()[keeper].children, tree.nodes()[keeper].children);
    EXPECT_EQ(replay.window().max, tree.window().max);
  }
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
      fixture.nodes[child].pin_cap_pf = 0.05;
    }
    const auto endpoint = fixture.endpoint(child, 4203);
    ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
    tree.trackSizingEdits();
    const auto before = tree.window();
    EXPECT_FALSE(tree.bypass(repeater));
    EXPECT_EQ(tree.nodes()[child].parent, repeater);
    EXPECT_EQ(tree.window().max, before.max);
    const auto parent_pose = tree.nodes()[parent].placement;
    if (!parent_pose) {
      FAIL() << "Expected a placed parent";
    }

    ASSERT_TRUE(tree.bypassWithParentRecenter(repeater, Objective::kCriticalDelay));
    EXPECT_EQ(tree.edits(), 1U);
    EXPECT_EQ(tree.sizingEdits(), resize_parent ? 1U : 0U);
    EXPECT_EQ(tree.nodes()[parent].cell, &fixture.masters[resize_parent ? 1U : 0U].liberty);
    EXPECT_FALSE(tree.nodes()[repeater].active);
    EXPECT_EQ(tree.nodes()[child].parent, parent);
    const auto recentered = tree.nodes()[parent].placement;
    if (!recentered) {
      FAIL() << "Expected a recentered parent placement";
    }
    EXPECT_NE(recentered->origin, parent_pose->origin);
    EXPECT_LE(tree.nodes()[parent].cap_pf, tree.nodes()[parent].cap_limit_pf);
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
  fixture.nodes.front().cell = &source;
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
  EXPECT_EQ(tree.nodes().front().children.size(), 2U);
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
  const auto old_output = fixture.nodes[fork].output;
  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  const auto median = tree.medianAnchor(0U, tree.nodes()[fork].children);
  const auto before = tree.window();
  ASSERT_EQ(median, (Point<int>{601, 101}));

  OptimizeClockDelay(tree);

  EXPECT_LT(tree.window().latest(), before.latest());
  EXPECT_LT(icts::ManhattanDbu(tree.nodes()[fork].output, median), icts::ManhattanDbu(old_output, median));
  EXPECT_LE(icts::ManhattanDbu(tree.nodes()[fork].output, median), 4.0);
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
    EXPECT_EQ(safe.nodes()[keeper].cell, &fixture.masters[1].liberty);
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
  const auto root_branch = std::ranges::find(snap->branches, std::string{"root"}, &Branch::net);
  const auto sub_branch = std::ranges::find(snap->branches, std::string{"sub"}, &Branch::net);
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
  root.input_limit_by_edge_ns = {0.02, 0.10};
  root.output_limit_by_edge_ns = {0.02, 0.10};
  root.input_limit_ns = root.output_limit_ns = 0.02;
  root.cap_pf = root.timing_cap_pf = 0.05;
  root.signal.slew = {0.015, 0.060, 0.015, 0.060};
  root.output_slew.values = {0.015, 0.060, 0.015, 0.060};
  const auto leaf = fixture.endpoint(0, 100);
  fixture.nodes[leaf].input_limit_by_edge_ns = {0.02, 0.10};
  fixture.nodes[leaf].input_limit_ns = 0.02;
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
    fixture.nodes.front().output_slew.values.fill(0.02);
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
  fanout.nodes.front().fanout_limit = 2U;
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
  cap.nodes[stage].output_slew.values.fill(0.04);
  cap.nodes[terminal].signal.slew.fill(0.04);
  for (const bool track : {false, true}) {
    SCOPED_TRACE(track);
    ClockTreeModel resized(cap.environment, cap.nodes);
    if (track) {
      resized.trackSizingEdits();
    }
    ASSERT_GT(resized.utilization(stage, false), 1.0);
    ASSERT_TRUE(resized.resize(stage, cap.masters[1], Objective::kMargin));
    ASSERT_TRUE(resized.nodes()[stage].placement.has_value());
    EXPECT_NE(resized.nodes()[stage].placement->origin, cap.nodes[stage].placement->origin);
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
  critical.nodes[clean_stage].output_slew.values.fill(0.015);
  critical.nodes[clean_terminal].signal.slew.fill(0.015);
  ClockTreeModel protected_delay(critical.environment, critical.nodes);
  EXPECT_FALSE(protected_delay.resize(clean_stage, critical.masters[1], Objective::kCriticalDelay));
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
    fixture.nodes[id].placement->origin = origin;
    fixture.nodes[id].input = origin + fixture.masters[0].geometry.input_offset_dbu;
    fixture.nodes[id].output = origin + fixture.masters[0].geometry.output_offset_dbu;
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

  EXPECT_EQ(tree.nodes()[v_buf].output.get_y(), 101);
  EXPECT_GE(tree.nodes()[v_buf].output.get_x(), 203);
  EXPECT_LE(tree.nodes()[v_buf].output.get_x(), 603);

  EXPECT_EQ(tree.nodes()[u1].output.get_y(), 101);
  EXPECT_EQ(tree.nodes()[u2].output.get_y(), 101);
  EXPECT_GE(tree.nodes()[u1].output.get_x(), 1003);
  EXPECT_LE(tree.nodes()[u2].output.get_x(), 1503);

  EXPECT_EQ(tree.nodes()[bal_buf].output, (Point<int>{2103, 301}));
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
  if (auto& placement = fixture.nodes[buf].placement; placement.has_value()) {
    placement->origin = {400, 104};
  } else {
    FAIL() << "Expected buffer placement";
  }
  fixture.nodes[buf].input = Point<int>{400, 104} + fixture.masters[0].geometry.input_offset_dbu;
  fixture.nodes[buf].output = Point<int>{400, 104} + fixture.masters[0].geometry.output_offset_dbu;
  fixture.endpoint(buf, 603);

  for (auto& node : fixture.nodes) {
    node.resize = false;
    node.remove = false;
  }

  ClockTreeModel tree(fixture.environment, std::move(fixture.nodes));
  OptimizeClockDelay(tree);
  EXPECT_EQ(tree.edits(), 0U);
  EXPECT_EQ(tree.nodes()[buf].output.get_y(), 104 + fixture.masters[0].geometry.output_offset_dbu.get_y());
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
  if (auto& placement = fixture.nodes[buf].placement; placement.has_value()) {
    placement->origin = {400, 300};
  } else {
    FAIL() << "Expected buffer placement";
  }
  fixture.nodes[buf].input = Point<int>{400, 300} + fixture.masters[0].geometry.input_offset_dbu;
  fixture.nodes[buf].output = Point<int>{400, 300} + fixture.masters[0].geometry.output_offset_dbu;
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
  EXPECT_EQ(tree.nodes()[buf].output.get_y(), 300 + fixture.masters[0].geometry.output_offset_dbu.get_y());

  untouched_mask[buf] = 1U;
  StraightenClockChains(tree, Objective::kStraighten, untouched_mask);
  EXPECT_GT(tree.edits(), 0U);
  EXPECT_EQ(tree.nodes()[buf].output.get_y(), 101);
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
    fixture.nodes[id].placement->origin = origin;
    fixture.nodes[id].input = origin + fixture.masters[0].geometry.input_offset_dbu;
    fixture.nodes[id].output = origin + fixture.masters[0].geometry.output_offset_dbu;
  };

  // Fast and critical reference branches bracket the detoured chain's timing window.
  const auto fast = fixture.stage(0U, 103);
  fixture.endpoint(fast, 103);
  const auto crit = fixture.stage(0U, 3003, 0U, 0.8);
  fixture.endpoint(crit, 3003, 0.01, 0.0);

  const auto start = fixture.stage(0U, 403, 0U, 0.05);
  fixture.nodes[start].cap_limit_pf = 0.012;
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

  EXPECT_GE(tree.nodes()[b2].output.get_x(), tree.nodes()[start].output.get_x());
  EXPECT_LE(tree.nodes()[b2].output.get_x(), tree.nodes()[end].input.get_x());
  EXPECT_GE(tree.nodes()[b3].output.get_x(), tree.nodes()[start].output.get_x());
  EXPECT_LE(tree.nodes()[b3].output.get_x(), tree.nodes()[end].input.get_x());
  EXPECT_LE(tree.window().latest(), before.latest() + kTimingEpsilonNs);
  EXPECT_LE(tree.window().skew(), before.skew() + kTimingEpsilonNs);

  const auto captured = tree.takeCapturedEdits();
  const auto chain_edit = std::ranges::find(captured, EditKind::kMoveChain, &ClockTreeEdit::kind);
  ASSERT_NE(chain_edit, captured.end());

  ClockTreeModel replayed(fixture.environment, std::move(nodes_copy));
  EXPECT_TRUE(replayed.replayEdit(*chain_edit, nullptr));
  EXPECT_EQ(replayed.nodes()[b2].output, tree.nodes()[b2].output);
  EXPECT_EQ(replayed.nodes()[b3].output, tree.nodes()[b3].output);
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
    fixture.nodes[id].placement->origin = origin;
    fixture.nodes[id].input = origin + fixture.masters[0].geometry.input_offset_dbu;
    fixture.nodes[id].output = origin + fixture.masters[0].geometry.output_offset_dbu;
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
  EXPECT_GT(tree.nodes()[b1].output.get_x(), 103);
  EXPECT_LT(tree.nodes()[b1].output.get_x(), 1101);
  EXPECT_GT(tree.nodes()[b2].output.get_x(), 103);
  EXPECT_LT(tree.nodes()[b2].output.get_x(), 1101);
  EXPECT_LE(tree.window().latest(), before.latest() + kTimingEpsilonNs);
  EXPECT_LE(tree.window().skew(), before.skew() + kTimingEpsilonNs);
}

TEST(UnifiedOpt, BypassRejectsMergingTrunkWhenChildWireSlewExceedsRobustLimit)
{
  for (const bool strict_robust_slew : {true, false}) {
    SCOPED_TRACE(strict_robust_slew);
    TreeFixture fixture(200.0, 0.001);
    fixture.environment.robust_slew_limit_ns = strict_robust_slew ? 0.08 : 0.25;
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
      const double child_wire_slew = tree.nodes()[child].signal.slew[2] - tree.nodes()[parent].output_slew.values[2];
      EXPECT_GT(child_wire_slew, icts::RobustTrunkWireSlewLimit(0.08));
      EXPECT_LE(child_wire_slew, icts::RobustTrunkWireSlewLimit(0.25));
    }
  }
}

}  // namespace
}  // namespace icts::optimization
