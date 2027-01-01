// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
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
#include "gtest/gtest.h"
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

namespace icts::unified_opt_test_fixtures {

using namespace icts::optimization;

constexpr double kTolerance = 1e-6;
constexpr std::array kTransitions{FastStaTransition::kRise, FastStaTransition::kFall};

inline auto makeMaster(std::string name, double area, double delay, double cap = 0.010) -> DriverMaster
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

inline auto placement() -> CellPlacementEnvironment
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

inline auto signal(double arrival) -> Signal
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
                    .target_ns = target},
        nodes{}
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
    kSharedBufferPolarity,
    kSharedBufferOmittedSense,
    kBatchRejected,
    kRepairRetained,
    kRepairEqualDrv,
    kRepairPartial,
    kRepairRejected,
    kCascadedSlewRepair,
    kPartialThenLegal,
    kRefinement
  };

  auto customizeScenarioLibraries(Scenario scenario, bool repair, bool reject_batch, bool cascade, bool refine, std::string& cap_lib,
                                  std::string& contracts_lib) -> void
  {
    const auto replace_after = [](std::string& models, std::string_view master, std::string_view old_text, std::string_view new_text) {
      const auto cell = models.find(master);
      ASSERT_NE(cell, std::string::npos);
      const auto offset = models.find(old_text, cell);
      const auto next_cell = models.find("  cell(", cell + master.size());
      ASSERT_LT(offset, next_cell);
      models.replace(offset, old_text.size(), new_text);
    };
    if (scenario == Scenario::kSharedBufferPolarity || scenario == Scenario::kSharedBufferOmittedSense) {
      replace_after(cap_lib, "cell(CAPTIGHTBUF)", R"(function : "A";)", R"(function : "!A";)");
      replace_after(cap_lib, "cell(CAPTIGHTBUF)", "timing_sense : positive_unate;",
                    scenario == Scenario::kSharedBufferOmittedSense ? "" : "timing_sense : negative_unate;");
    }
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
  }

  void initialize(Scenario scenario = Scenario::kSizing, bool independent_clocks = false)
  {
    using icts_test::toolkit::io::WriteTextArtifact;
    const bool reject_batch = scenario == Scenario::kBatchRejected;
    const bool cascade = scenario == Scenario::kCascadedSlewRepair || scenario == Scenario::kPartialThenLegal;
    const bool repair = scenario == Scenario::kRepairRetained || scenario == Scenario::kRepairEqualDrv || scenario == Scenario::kRepairPartial
                        || scenario == Scenario::kRepairRejected || cascade;
    const bool refine = scenario == Scenario::kRefinement;
    const bool shared_buffer = scenario == Scenario::kSharedBufferPolarity || scenario == Scenario::kSharedBufferOmittedSense;
    const bool tighten_materialized_slew = scenario != Scenario::kSizing && !shared_buffer;
    const bool include_intermediate = repair || reject_batch || shared_buffer;
    std::vector<const char*> masters = include_intermediate ? std::vector{"GOODBUF", "CAPTIGHTBUF", "CAPLOOSEBUF"} : std::vector{"GOODBUF", "CAPLOOSEBUF"};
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
    customizeScenarioLibraries(scenario, repair, reject_batch, cascade, refine, cap_lib, contracts_lib);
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
  std::filesystem::path _dir{};
};

}  // namespace icts::unified_opt_test_fixtures
