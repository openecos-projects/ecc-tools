// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "IdbDesign.h"
#include "IdbInstance.h"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "data_manager/adapter/fast_sta/state/FastSTATypes.hh"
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
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/optimization/ClockOptimizer.hh"
#include "synthesis/realization/BufferInsertion.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "synthesis/realization/ClockNetlistOps.hh"
#include "toolkit/io/TestArtifactIO.hh"

namespace icts {
struct DesignClockGraphTestAccess
{
  static auto stageGateResize(Design& design, const Clock& clock, const PreexistingInstEdit& edit, const std::map<std::string, Point<int>>& pin_locations,
                              ClockGateResizeReceipt receipt) -> bool
  {
    if (!design.stageClockGateResize(clock, edit, true, pin_locations)) {
      return false;
    }
    design._preexisting_clock_edits.gate_resizes.push_back(std::move(receipt));
    return true;
  }
};
}  // namespace icts

namespace icts::optimization {
namespace {

class ClockGateTrialTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    using icts_test::toolkit::io::WriteTextArtifact;
    static int counter = 0;
    _dir = std::filesystem::temp_directory_path()
           / ("icts_clock_gate_trial_test_" + std::to_string(getpid()) + "_" + std::to_string(++counter));
    std::filesystem::remove_all(_dir);
    std::filesystem::create_directories(_dir);

    ASSERT_TRUE(WriteTextArtifact(_dir / "tech.lef", R"lef(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 100 ;
END UNITS
SITE core
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 1 BY 2 ;
END core
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
  RESISTANCE RPERSQ 0.01 ;
  CAPACITANCE CPERSQDIST 0.0001 ;
  EDGECAPACITANCE 0.00004 ;
END M1
LAYER V1
  TYPE CUT ;
  RESISTANCE 12.0 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
  RESISTANCE RPERSQ 0.01 ;
  CAPACITANCE CPERSQDIST 0.0001 ;
  EDGECAPACITANCE 0.00004 ;
END M2
VIA V1_DEF DEFAULT
  RESISTANCE 1.0 ;
  LAYER M1 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ; RECT -0.05 -0.05 0.05 0.05 ;
  LAYER M2 ; RECT -0.05 -0.05 0.05 0.05 ;
END V1_DEF
END LIBRARY
)lef"));

    ASSERT_TRUE(WriteTextArtifact(_dir / "cells.lef", R"lef(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO BUF_X1
  CLASS CORE ;
  ORIGIN 0 0 ;
  FOREIGN BUF_X1 0 0 ;
  SIZE 1 BY 2 ;
  SYMMETRY X Y ;
  SITE core ;
  PIN A
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.1 0.8 0.3 1.2 ; END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    PORT LAYER M1 ; RECT 0.7 0.8 0.9 1.2 ; END
  END Y
END BUF_X1
MACRO INV_X2
  CLASS CORE ;
  ORIGIN 0 0 ;
  FOREIGN INV_X2 0 0 ;
  SIZE 2 BY 2 ;
  SYMMETRY X Y ;
  SITE core ;
  PIN A
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.1 0.8 0.3 1.2 ; END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    PORT LAYER M1 ; RECT 1.7 0.8 1.9 1.2 ; END
  END Y
END INV_X2
MACRO BUF_X4
  CLASS CORE ;
  ORIGIN 0 0 ;
  FOREIGN BUF_X4 0 0 ;
  SIZE 3 BY 2 ;
  SYMMETRY X Y ;
  SITE core ;
  PIN A
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.1 0.8 0.3 1.2 ; END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    PORT LAYER M1 ; RECT 2.7 0.8 2.9 1.2 ; END
  END Y
END BUF_X4
MACRO ICG_X1
  CLASS CORE ;
  ORIGIN 0 0 ;
  FOREIGN ICG_X1 0 0 ;
  SIZE 1 BY 2 ;
  SYMMETRY X Y ;
  SITE core ;
  PIN CK
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.1 0.8 0.3 1.2 ; END
  END CK
  PIN E
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.4 0.8 0.6 1.2 ; END
  END E
  PIN GCK
    DIRECTION OUTPUT ;
    PORT LAYER M1 ; RECT 0.7 0.8 0.9 1.2 ; END
  END GCK
END ICG_X1
MACRO ICG_X2
  CLASS CORE ;
  ORIGIN 0 0 ;
  FOREIGN ICG_X2 0 0 ;
  SIZE 1 BY 2 ;
  SYMMETRY X Y ;
  SITE core ;
  PIN CK
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.1 0.8 0.3 1.2 ; END
  END CK
  PIN E
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.4 0.8 0.6 1.2 ; END
  END E
  PIN GCK
    DIRECTION OUTPUT ;
    PORT LAYER M1 ; RECT 0.7 0.8 0.9 1.2 ; END
  END GCK
END ICG_X2
MACRO SEQ
  CLASS CORE ;
  ORIGIN 0 0 ;
  FOREIGN SEQ 0 0 ;
  SIZE 1 BY 2 ;
  SYMMETRY X Y ;
  SITE core ;
  PIN CLK
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.1 0.8 0.3 1.2 ; END
  END CLK
  PIN D
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.4 0.8 0.6 1.2 ; END
  END D
  PIN Q
    DIRECTION OUTPUT ;
    PORT LAYER M1 ; RECT 0.7 0.8 0.9 1.2 ; END
  END Q
END SEQ
END LIBRARY
)lef"));

    ASSERT_TRUE(WriteTextArtifact(_dir / "trial.lib", R"lib(
library(ClockGateTrialLib) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  voltage_unit : "1V";
  current_unit : "1mA";
  leakage_power_unit : "1nW";
  nom_voltage : 1;
  nom_temperature : 25;
  nom_process : 1;
  input_threshold_pct_rise : 50;
  input_threshold_pct_fall : 50;
  output_threshold_pct_rise : 50;
  output_threshold_pct_fall : 50;
  slew_lower_threshold_pct_rise : 20;
  slew_upper_threshold_pct_rise : 80;
  slew_lower_threshold_pct_fall : 20;
  slew_upper_threshold_pct_fall : 80;
  lu_table_template(delay_small) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1("0.01, 1.0");
    index_2("0.01, 1.0");
  }
  lu_table_template(delay_mid) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1("0.01, 1.0");
    index_2("0.01, 1.5");
  }
  lu_table_template(delay_large) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1("0.01, 1.0");
    index_2("0.01, 2.0");
  }
  lu_table_template(constraint) {
    variable_1 : constrained_pin_transition;
    variable_2 : related_pin_transition;
    index_1("0.01, 1.0");
    index_2("0.01, 1.0");
  }
  power_lut_template(power) {
    variable_1 : input_transition_time;
    variable_2 : total_output_net_capacitance;
    index_1("0.01, 1.0");
    index_2("0.01, 2.0");
  }
  cell(BUF_X1) {
    area : 1.0;
    cell_leakage_power : 0;
    pin(A) { direction : input; capacitance : 0.01; max_transition : 0.5; }
    pin(Y) {
      direction : output; function : "A"; max_capacitance : 0.15;
      timing() {
        related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(delay_small) { values("0.05, 0.08", "0.06, 0.09"); }
        cell_fall(delay_small) { values("0.05, 0.08", "0.06, 0.09"); }
        rise_transition(delay_small) { values("0.03, 0.05", "0.04, 0.06"); }
        fall_transition(delay_small) { values("0.03, 0.05", "0.04, 0.06"); }
      }
      internal_power() {
        related_pin : "A";
        rise_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
        fall_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
      }
    }
  }
  cell(INV_X2) {
    area : 1.5;
    cell_leakage_power : 0;
    pin(A) { direction : input; capacitance : 0.015; max_transition : 0.5; }
    pin(Y) {
      direction : output; function : "!A"; max_capacitance : 0.5;
      timing() {
        related_pin : "A"; timing_sense : negative_unate; timing_type : combinational;
        cell_rise(delay_mid) { values("0.03, 0.05", "0.04, 0.06"); }
        cell_fall(delay_mid) { values("0.03, 0.05", "0.04, 0.06"); }
        rise_transition(delay_mid) { values("0.02, 0.04", "0.03, 0.05"); }
        fall_transition(delay_mid) { values("0.02, 0.04", "0.03, 0.05"); }
      }
      internal_power() {
        related_pin : "A";
        rise_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
        fall_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
      }
    }
  }
  cell(BUF_X4) {
    area : 2.0;
    cell_leakage_power : 0;
    pin(A) { direction : input; capacitance : 0.02; max_transition : 0.5; }
    pin(Y) {
      direction : output; function : "A"; max_capacitance : 0.5;
      timing() {
        related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(delay_large) { values("0.03, 0.05", "0.04, 0.06"); }
        cell_fall(delay_large) { values("0.03, 0.05", "0.04, 0.06"); }
        rise_transition(delay_large) { values("0.02, 0.04", "0.03, 0.05"); }
        fall_transition(delay_large) { values("0.02, 0.04", "0.03, 0.05"); }
      }
      internal_power() {
        related_pin : "A";
        rise_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
        fall_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
      }
    }
  }
  cell(ICG_X1) {
    area : 1.0;
    cell_leakage_power : 0;
    cell_footprint : "icg";
    threshold_voltage_group : "svt";
    clock_gating_integrated_cell : "latch_posedge_precontrol";
    latch(IQ, IQN) { enable : "!CK"; data_in : "E"; }
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.02; max_transition : 0.5; }
    pin(E) {
      direction : input; clock_gate_enable_pin : true; capacitance : 0.01; max_transition : 0.5;
      timing() {
        related_pin : "CK"; timing_type : setup_rising;
        rise_constraint(constraint) { values("0.02, 0.02", "0.02, 0.02"); }
        fall_constraint(constraint) { values("0.02, 0.02", "0.02, 0.02"); }
      }
      timing() {
        related_pin : "CK"; timing_type : hold_rising;
        rise_constraint(constraint) { values("0.01, 0.01", "0.01, 0.01"); }
        fall_constraint(constraint) { values("0.01, 0.01", "0.01, 0.01"); }
      }
    }
    pin(GCK) {
      direction : output; clock_gate_out_pin : true; function : "CK & IQ"; max_capacitance : 0.5;
      timing() {
        related_pin : "CK"; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(delay_small) { values("0.06, 0.08", "0.06, 0.08"); }
        cell_fall(delay_small) { values("0.06, 0.08", "0.06, 0.08"); }
        rise_transition(delay_small) { values("0.03, 0.04", "0.03, 0.04"); }
        fall_transition(delay_small) { values("0.03, 0.04", "0.03, 0.04"); }
      }
      internal_power() {
        related_pin : "CK";
        rise_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
        fall_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
      }
    }
  }
  cell(ICG_X2) {
    area : 2.0;
    cell_leakage_power : 0;
    cell_footprint : "icg";
    threshold_voltage_group : "svt";
    clock_gating_integrated_cell : "latch_posedge_precontrol";
    latch(IQ, IQN) { enable : "!CK"; data_in : "E"; }
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.20; max_transition : 0.5; }
    pin(E) {
      direction : input; clock_gate_enable_pin : true; capacitance : 0.01; max_transition : 0.5;
      timing() {
        related_pin : "CK"; timing_type : setup_rising;
        rise_constraint(constraint) { values("0.02, 0.02", "0.02, 0.02"); }
        fall_constraint(constraint) { values("0.02, 0.02", "0.02, 0.02"); }
      }
      timing() {
        related_pin : "CK"; timing_type : hold_rising;
        rise_constraint(constraint) { values("0.01, 0.01", "0.01, 0.01"); }
        fall_constraint(constraint) { values("0.01, 0.01", "0.01, 0.01"); }
      }
    }
    pin(GCK) {
      direction : output; clock_gate_out_pin : true; function : "CK & IQ"; max_capacitance : 1.0;
      timing() {
        related_pin : "CK"; timing_sense : positive_unate; timing_type : combinational;
        cell_rise(delay_large) { values("0.03, 0.05", "0.03, 0.05"); }
        cell_fall(delay_large) { values("0.03, 0.05", "0.03, 0.05"); }
        rise_transition(delay_large) { values("0.02, 0.03", "0.02, 0.03"); }
        fall_transition(delay_large) { values("0.02, 0.03", "0.02, 0.03"); }
      }
      internal_power() {
        related_pin : "CK";
        rise_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
        fall_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
      }
    }
  }
  cell(SEQ) {
    area : 1.0;
    cell_leakage_power : 0;
    ff(IQ, IQN) { clocked_on : "CLK"; next_state : "D"; }
    pin(CLK) { direction : input; clock : true; capacitance : 0.01; max_transition : 0.5; }
    pin(D) {
      direction : input; capacitance : 0.01; max_transition : 0.5;
      timing() {
        related_pin : "CLK"; timing_type : setup_rising;
        rise_constraint(constraint) { values("0.02, 0.04", "0.06, 0.08"); }
        fall_constraint(constraint) { values("0.03, 0.05", "0.07, 0.09"); }
      }
      timing() {
        related_pin : "CLK"; timing_type : hold_rising;
        rise_constraint(constraint) { values("0.01, 0.02", "0.03, 0.04"); }
        fall_constraint(constraint) { values("0.02, 0.03", "0.04, 0.05"); }
      }
    }
    pin(Q) {
      direction : output; function : "IQ"; max_capacitance : 1.0;
      timing() {
        related_pin : "CLK"; timing_type : rising_edge;
        cell_rise(delay_small) { values("0.1, 0.2", "0.3, 0.4"); }
        cell_fall(delay_small) { values("0.2, 0.3", "0.4, 0.5"); }
        rise_transition(delay_small) { values("0.03, 0.05", "0.06, 0.08"); }
        fall_transition(delay_small) { values("0.05, 0.07", "0.08, 0.10"); }
      }
      internal_power() {
        related_pin : "CLK";
        rise_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
        fall_power(power) { values("0.001, 0.002", "0.001, 0.002"); }
      }
    }
  }
}
)lib"));

    ASSERT_TRUE(WriteTextArtifact(_dir / "design.def", R"def(
VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN trial_top ;
UNITS DISTANCE MICRONS 100 ;
DIEAREA ( 0 0 ) ( 4000 2000 ) ;
ROW row_0 core 0 200 N DO 40 BY 1 STEP 100 0 ;
ROW row_1 core 0 600 N DO 40 BY 1 STEP 100 0 ;
ROW row_2 core 0 1000 N DO 40 BY 1 STEP 100 0 ;
TRACKS X 0 DO 200 STEP 20 LAYER M1 M2 ;
TRACKS Y 0 DO 100 STEP 20 LAYER M1 M2 ;
COMPONENTS 3 ;
- icg_u1 ICG_X1 + PLACED ( 800 600 ) N ;
- ff_gated SEQ + PLACED ( 1400 600 ) N ;
- ff_sib SEQ + PLACED ( 1400 1000 ) N ;
END COMPONENTS
PINS 2 ;
- clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -10 -10 ) ( 10 10 ) + PLACED ( 100 600 ) N ;
- data_out + NET q_gated + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( -10 -10 ) ( 10 10 ) + PLACED ( 2000 600 ) N ;
END PINS
NETS 4 ;
- clk ( PIN clk ) ( icg_u1 CK ) ( ff_sib CLK ) + USE CLOCK ;
- gclk ( icg_u1 GCK ) ( ff_gated CLK ) + USE CLOCK ;
- sig_e ( ff_sib Q ) ( icg_u1 E ) ( ff_gated D ) + USE SIGNAL ;
- q_gated ( ff_gated Q ) ( ff_sib D ) ( PIN data_out ) + USE SIGNAL ;
END NETS
END DESIGN
)def"));

    ASSERT_TRUE(WriteTextArtifact(_dir / "clock.sdc", "create_clock -name clk -period 5.0 [get_ports clk]\n"));
  }

  void TearDown() override
  {
    DataManager::destroyInst();
    dmInst->reset();
    std::error_code ec;
    std::filesystem::remove_all(_dir, ec);
  }

  void initSession(const std::vector<std::string>& buffers, double max_cap = 0.5)
  {
    using icts_test::toolkit::io::WriteTextArtifact;
    dmInst->reset();
    ASSERT_TRUE(dmInst->readLef({(_dir / "tech.lef").string()}, true));
    ASSERT_TRUE(dmInst->readLef({(_dir / "cells.lef").string()}, false));
    ASSERT_TRUE(dmInst->readDef((_dir / "design.def").string()));
    dmInst->get_idb_design()->get_instance_list()->find_instance("ff_gated")->set_as_flip_flop_flag();
    dmInst->get_idb_design()->get_instance_list()->find_instance("ff_sib")->set_as_flip_flop_flag();
    dmInst->get_config().set_lib_paths({(_dir / "trial.lib").string()});
    dmInst->get_config().set_sdc_path((_dir / "clock.sdc").string());
    dmInst->get_config().set_routing_layer_1st("M1");

    const nlohmann::json config{{"skew_bound", 0.08},
                                {"root_input_slew", 0.02},
                                {"max_cap", max_cap},
                                {"max_buf_tran", 0.5},
                                {"max_sink_tran", 0.5},
                                {"max_fanout", 16},
                                {"routing_layer", {1}},
                                {"buffer_type", buffers}};
    ASSERT_TRUE(WriteTextArtifact(_dir / "cts.json", config.dump()));
    DataManager::initInst();
    const auto status = CTSDM.input({.config_file = (_dir / "cts.json").string(), .work_dir = _dir.string()});
    ASSERT_TRUE(status.ok()) << status.message;
  }

  // Synthesize a shared BUF_X1 trunk driving icg_u1 and ff_sib, and stage a
  // construction-time resize icg_u1 (ICG_X1 -> ICG_X2) on the draft design.
  auto prepareResizedDraft(std::unique_ptr<Design>& draft, ClockLayout& layout, ClockPlacementCache& cache, bool lock_shared_buf = false) -> Inst*
  {
    draft = CTSDM.cloneDesign();
    auto* clock = draft->findClock("clk", "clk");
    EXPECT_NE(clock, nullptr);
    auto* root_net = clock->get_clock_source_net();
    EXPECT_NE(root_net, nullptr);
    auto* icg_ck = draft->findPin("icg_u1/CK");
    auto* sib_clk = draft->findPin("ff_sib/CLK");
    EXPECT_NE(icg_ck, nullptr);
    EXPECT_NE(sib_clk, nullptr);

    ClockBuildResult build;
    auto buf = topology::CreateBufferInstance(build.output, "shared_buf", "BUF_X1", "A", "Y", {400, 600});
    buf.inst->set_placement_status(lock_shared_buf ? PlacementStatus::kFixed : PlacementStatus::kPlaced);
    buf.inst->set_orientation(CellOrientation::kN);
    buf.inst->set_master_pin_geometry(CellOrientation::kN);
    buf.input_pin->set_location({420, 700});
    buf.output_pin->set_location({480, 700});
    topology::ReconnectExistingNet({.net = root_net, .driver = root_net->get_driver(), .sinks = {buf.input_pin}});
    topology::CreateNet(build.output, "shared_net", buf.output_pin, {icg_ck, sib_clk});
    build.output.tree_output.root_net = root_net;
    EXPECT_TRUE(ClockNetlistOps::attachInsertedObjects(
        {draft.get(), clock, &build.output.inserted_insts, &build.output.inserted_pins, &build.output.inserted_nets, &build.output.propagation_arcs}));

    auto* icg = draft->findInst("icg_u1");
    EXPECT_NE(icg, nullptr);
    PreexistingInstEdit edit{.inst_name = "icg_u1",
                             .original_master = "ICG_X1",
                             .new_master = "ICG_X2",
                             .original_location = icg->get_location(),
                             .new_location = icg->get_location(),
                             .original_orientation = CellOrientation::kN,
                             .new_orientation = CellOrientation::kN,
                             .resize_input = "CK",
                             .resize_output = "GCK"};
    EXPECT_TRUE(CTSDM.getWrapper().captureClockResizePinBindings(edit));
    const auto geom = CTSDM.getWrapper().queryCellMasterGeometry("ICG_X2");
    EXPECT_TRUE(geom.has_value());
    const auto oriented = geom->oriented(CellOrientation::kN);
    EXPECT_TRUE(oriented.has_value());
    auto pin_locs = oriented->signal_pin_offsets;
    for (auto& [port, pt] : pin_locs) {
      pt = pt + icg->get_location();
    }
    EXPECT_TRUE(DesignClockGraphTestAccess::stageGateResize(*draft, *clock, edit, pin_locs,
                                                            ClockGateResizeReceipt{.gate = "icg_u1", .resized_instances = {"icg_u1"}}));
    EXPECT_TRUE(draft->rebuildClockDAG());

    layout.reset();
    layout.set_design_dbu_per_um(100.0);
    auto& clock_layout = layout.ensureClock("clk", "clk", 0U);
    layout.addNet({.clock_name = "clk", .net_name = "clk", .role = LayoutNetRole::kClockSource, .routed_segments = {}, .flyline_segments = {}});
    layout.addNet({.clock_name = "clk", .net_name = "shared_net", .role = LayoutNetRole::kDownstream, .routed_segments = {}, .flyline_segments = {}});
    layout.addNet({.clock_name = "clk", .net_name = "gclk", .role = LayoutNetRole::kDownstream, .routed_segments = {}, .flyline_segments = {}});
    clock_layout.insts.push_back({.clock_name = "clk",
                                  .inst_name = "shared_buf",
                                  .cell_master = "BUF_X1",
                                  .origin = {400, 600},
                                  .width_dbu = 100,
                                  .height_dbu = 200,
                                  .role = LayoutInstRole::kTopologyBuffer});
    EXPECT_TRUE(ClockLayoutProjection::refreshNetGeometry(layout, *draft).ok());
    EXPECT_TRUE(cache.refreshOccupied(*draft, CTSDM.getWrapper()));
    return draft->findInst("shared_buf");
  }

  std::filesystem::path _dir;
};

TEST_F(ClockGateTrialTest, UpgradeSharedBufferSkipsInverterAndSelectsNonInvertingMaster)
{
  // INV_X2 has cap_axis=1.5 / area=1.5 between BUF_X1 (1.0) and BUF_X4 (2.0).
  // Upgrading a non-inverting shared buffer must skip INV_X2 and select BUF_X4.
  initSession({"BUF_X1", "INV_X2", "BUF_X4"});
  std::unique_ptr<Design> draft;
  ClockLayout layout;
  ClockPlacementCache cache;
  auto* shared_buf = prepareResizedDraft(draft, layout, cache);
  ASSERT_NE(shared_buf, nullptr);
  ASSERT_EQ(shared_buf->get_cell_master(), "BUF_X1");

  FastStaGateBatch batch;
  batch.phase = FastStaGateBatch::Phase::kTrial;
  int round = 0;
  std::string upgraded_master;
  const std::vector<std::string> allowed{"BUF_X1", "INV_X2", "BUF_X4"};
  const bool ok = RunClockGateTrial(*draft, layout, CTSDM.getDesign(), CTSDM.getWrapper(), &cache, nullptr, allowed, batch, [&]() {
    ++round;
    if (round == 1) {
      batch.reason = "new_negative";
      batch.rejected = {"clk", "clk", FastStaLaunchRole::kRegister, FastStaTimingCheckKind::kHold, false, false, false, 0U};
      batch.failed_clock_pins = {"ff_sib/CLK", "ff_sib/CLK"};
      return false;
    }
    const auto* current_buf = draft->findInst("shared_buf");
    EXPECT_NE(current_buf, nullptr);
    if (current_buf != nullptr) {
      upgraded_master = current_buf->get_cell_master();
    }
    return true;
  });

  EXPECT_TRUE(ok);
  EXPECT_EQ(round, 2);
  EXPECT_EQ(upgraded_master, "BUF_X4");
}

TEST_F(ClockGateTrialTest, KeyMismatchAfterUpgradeRollsBackSharedBufferAndRestoresGate)
{
  initSession({"BUF_X1", "BUF_X4"});
  std::unique_ptr<Design> draft;
  ClockLayout layout;
  ClockPlacementCache cache;
  auto* shared_buf = prepareResizedDraft(draft, layout, cache);
  ASSERT_NE(shared_buf, nullptr);

  FastStaGateBatch batch;
  batch.phase = FastStaGateBatch::Phase::kTrial;
  int round = 0;
  std::string master_after_upgrade;
  std::string master_after_key_mismatch;
  const std::vector<std::string> allowed{"BUF_X1", "BUF_X4"};
  const bool ok = RunClockGateTrial(*draft, layout, CTSDM.getDesign(), CTSDM.getWrapper(), &cache, nullptr, allowed, batch, [&]() {
    ++round;
    if (round == 1) {
      batch.reason = "new_negative";
      batch.rejected = {"clk", "clk", FastStaLaunchRole::kRegister, FastStaTimingCheckKind::kHold, false, false, false, 0U};
      batch.failed_clock_pins = {"ff_sib/CLK", "ff_sib/CLK"};
      return false;
    }
    if (round == 2) {
      const auto* current_buf = draft->findInst("shared_buf");
      EXPECT_NE(current_buf, nullptr);
      if (current_buf != nullptr) {
        master_after_upgrade = current_buf->get_cell_master();
      }
      batch.reason = "key_mismatch";
      batch.rejected = {"clk", "clk", FastStaLaunchRole::kRegister, FastStaTimingCheckKind::kSetup, false, false, false, 0U};
      batch.failed_clock_pins = {"ff_gated/CLK", "ff_sib/CLK"};
      return false;
    }
    const auto* current_buf = draft->findInst("shared_buf");
    EXPECT_NE(current_buf, nullptr);
    if (current_buf != nullptr) {
      master_after_key_mismatch = current_buf->get_cell_master();
    }
    return true;
  });

  EXPECT_TRUE(ok);
  EXPECT_EQ(round, 3);
  EXPECT_EQ(master_after_upgrade, "BUF_X4");
  EXPECT_EQ(master_after_key_mismatch, "BUF_X1");
  EXPECT_EQ(draft->findInst("icg_u1")->get_cell_master(), "ICG_X1");
  EXPECT_TRUE(draft->preexisting_clock_edits().gate_resizes.empty());
}

TEST_F(ClockGateTrialTest, NoClockWitnessRollsBackSpeculativeUpgradesBeforeStopping)
{
  initSession({"BUF_X1", "BUF_X4"});
  std::unique_ptr<Design> draft;
  ClockLayout layout;
  ClockPlacementCache cache;
  auto* shared_buf = prepareResizedDraft(draft, layout, cache);
  ASSERT_NE(shared_buf, nullptr);

  FastStaGateBatch batch;
  batch.phase = FastStaGateBatch::Phase::kTrial;
  int round = 0;
  const std::vector<std::string> allowed{"BUF_X1", "BUF_X4"};
  const bool ok = RunClockGateTrial(*draft, layout, CTSDM.getDesign(), CTSDM.getWrapper(), &cache, nullptr, allowed, batch, [&]() {
    ++round;
    if (round == 1) {
      batch.reason = "new_negative";
      batch.rejected = {"clk", "clk", FastStaLaunchRole::kRegister, FastStaTimingCheckKind::kHold, false, false, false, 0U};
      batch.failed_clock_pins = {"ff_sib/CLK", "ff_sib/CLK"};
      return false;
    }
    batch.reason.clear();
    batch.failed_clock_pins.clear();
    return false;
  });

  EXPECT_FALSE(ok);
  ASSERT_NE(draft->findInst("shared_buf"), nullptr);
  EXPECT_EQ(draft->findInst("shared_buf")->get_cell_master(), "BUF_X1");
  ASSERT_NE(draft->findInst("icg_u1"), nullptr);
  EXPECT_EQ(draft->findInst("icg_u1")->get_cell_master(), "ICG_X1");
  EXPECT_TRUE(draft->preexisting_clock_edits().gate_resizes.empty());
}

TEST_F(ClockGateTrialTest, OptimizeClockTreeFallsBackNonFatallyWhenResizedGateCausesTrialFailure)
{
  // BUF_X1 max_capacitance = 0.15 pF, and shared_buf is fixed so legalize()
  // cannot resize/buffer it. Resized ICG_X2 has CK cap = 0.20 pF (violates
  // shared_net -> legalize() fails with no clock witness), while pre-resize
  // ICG_X1 has CK cap = 0.02 pF (legal). OptimizeClockTree must restore the
  // pre-resize tree instead of failing with unified_opt_clock_path_capture_unavailable.
  initSession({"BUF_X1"}, /*max_cap=*/0.15);
  std::unique_ptr<Design> draft;
  ClockLayout layout;
  ClockPlacementCache cache;
  auto* shared_buf = prepareResizedDraft(draft, layout, cache, /*lock_shared_buf=*/true);
  ASSERT_NE(shared_buf, nullptr);

  ClockGateResizeBaseline baseline;
  std::vector<std::pair<std::string, std::string>> resized_clocks;
  const auto summary = OptimizeClockTree(CTSDM, draft, layout, false, nullptr, &cache, nullptr, &baseline, &resized_clocks, nullptr);

  EXPECT_TRUE(summary.success) << "reason=" << summary.reason;
  EXPECT_EQ(draft->findInst("icg_u1")->get_cell_master(), "ICG_X1");
  EXPECT_TRUE(draft->preexisting_clock_edits().gate_resizes.empty());
}

TEST_F(ClockGateTrialTest, VerifyClockCheckpointsRollsBackToEarlierPassingSnapshot)
{
  auto make_snapshot = [](const std::string& marker) {
    auto design = std::make_unique<Design>();
    design->makeInst(marker);
    ClockLayout layout;
    layout.ensureClock(marker, marker + "_net", 0U);
    return std::pair{std::move(design), std::move(layout)};
  };

  auto [current, layout] = make_snapshot("cp6_polish");
  auto [cp4_design, cp4_layout] = make_snapshot("cp4_power_area");
  auto [cp1_design, cp1_layout] = make_snapshot("cp1_initial");
  std::vector<ClockCheckpoint> history;
  history.push_back({0U, std::move(cp1_design), std::move(cp1_layout)});
  history.push_back({3U, std::move(cp4_design), std::move(cp4_layout)});

  std::vector<std::string> attempted;
  const bool ok = VerifyClockCheckpoints(current, layout, history, [&]() {
    const auto name = layout.get_clocks().front().clock_name;
    attempted.push_back(name);
    return name == "cp4_power_area";
  });

  EXPECT_TRUE(ok);
  EXPECT_EQ(attempted, (std::vector<std::string>{"cp6_polish", "cp4_power_area"}));
  ASSERT_NE(current->findInst("cp4_power_area"), nullptr);
  EXPECT_EQ(layout.get_clocks().front().clock_name, "cp4_power_area");
  EXPECT_EQ(history.size(), 1U);
}

TEST_F(ClockGateTrialTest, OptimizeClockTreePopulatesVerifiedFinalTimingContext)
{
  initSession({"BUF_X1"}, /*max_cap=*/0.15);
  std::unique_ptr<Design> draft;
  ClockLayout layout;
  ClockPlacementCache cache;
  auto* shared_buf = prepareResizedDraft(draft, layout, cache, /*lock_shared_buf=*/true);
  ASSERT_NE(shared_buf, nullptr);

  ClockGateResizeBaseline baseline;
  std::vector<std::pair<std::string, std::string>> resized_clocks;
  ScopedFastStaContext final_timing;
  const auto summary = OptimizeClockTree(CTSDM, draft, layout, false, nullptr, &cache, nullptr, &baseline, &resized_clocks, &final_timing);

  EXPECT_TRUE(summary.success) << "reason=" << summary.reason;
  EXPECT_TRUE(final_timing.id().has_value());
}

}  // namespace
}  // namespace icts::optimization
