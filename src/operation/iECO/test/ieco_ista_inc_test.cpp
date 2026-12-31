// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "STAInterface.hpp"
#include "graph/TimingStateQuery.hpp"
#include "idm.h"
#include "ieco/eco_session.hpp"
#include "ieco_cell_classification.hpp"

namespace {

namespace fs = std::filesystem;

void check(bool cond, const std::string& msg) {
  if (!cond) throw std::runtime_error("ieco_ista_inc_test failed: " + msg);
}

void writeText(const fs::path& p, const std::string& content) {
  std::ofstream out(p);
  check(static_cast<bool>(out), "failed to write " + p.string());
  out << content;
}

const char* kTechLef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
SITE core
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 0.200 BY 1.000 ;
END core
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  WIDTH 0.100 ;
  RESISTANCE RPERSQ 0.5 ;
  CAPACITANCE CPERSQDIST 0.0002 ;
  EDGECAPACITANCE 0.00005 ;
END M1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  WIDTH 0.100 ;
  RESISTANCE RPERSQ 0.4 ;
  CAPACITANCE CPERSQDIST 0.00018 ;
  EDGECAPACITANCE 0.00004 ;
END M2
END LIBRARY
)LEF";

const char* kCellLef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;

MACRO BUFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
END BUFX1

MACRO BUFX2
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.800 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.4 0.75 0.6 ; END END Y
END BUFX2

MACRO INVX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
END INVX1

MACRO NAND3X1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.800 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.20 0.4 0.30 0.6 ; END END B
  PIN C DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.35 0.4 0.45 0.6 ; END END C
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.4 0.75 0.6 ; END END Y
END NAND3X1

MACRO DFFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END D
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.40 0.4 0.50 0.6 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.40 0.4 1.50 0.6 ; END END Q
END DFFX1

MACRO ICGX0P5
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.200 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END E
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.40 0.4 0.50 0.6 ; END END CK
  PIN ECK DIRECTION OUTPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 1.00 0.4 1.10 0.6 ; END END ECK
END ICGX0P5

MACRO ICGX4
  CLASS CORE ; ORIGIN 0 0 ; SIZE 2.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END E
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.40 0.4 0.50 0.6 ; END END CK
  PIN ECK DIRECTION OUTPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 2.20 0.4 2.30 0.6 ; END END ECK
END ICGX4

MACRO ICGNX0P5
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.200 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END E
  PIN CKN DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.40 0.4 0.50 0.6 ; END END CKN
  PIN ECK DIRECTION OUTPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 1.00 0.4 1.10 0.6 ; END END ECK
END ICGNX0P5

END LIBRARY
)LEF";

std::string makeLiberty(const std::string& lib_name, double voltage, double temp, double delay_scale) {
  auto d = [&](double v) { return std::to_string(v * delay_scale); };
  std::string s = "library (" + lib_name + ") {\n"
      "  delay_model : table_lookup;\n"
      "  time_unit : \"1ps\";\n"
      "  voltage_unit : \"1V\";\n"
      "  current_unit : \"1mA\";\n"
      "  pulling_resistance_unit : \"1kohm\";\n"
      "  capacitive_load_unit (1, pf);\n"
      "  leakage_power_unit : \"1nW\";\n"
      "  nom_process : 1.0;\n"
      "  nom_temperature : " + std::to_string(temp) + ";\n"
      "  nom_voltage : " + std::to_string(voltage) + ";\n"
      "  slew_lower_threshold_pct_rise : 20.0;\n"
      "  slew_upper_threshold_pct_rise : 80.0;\n"
      "  slew_lower_threshold_pct_fall : 20.0;\n"
      "  slew_upper_threshold_pct_fall : 80.0;\n"
      "  input_threshold_pct_rise : 50.0;\n"
      "  input_threshold_pct_fall : 50.0;\n"
      "  output_threshold_pct_rise : 50.0;\n"
      "  output_threshold_pct_fall : 50.0;\n"
      "  lu_table_template (lut_2x2) {\n"
      "    variable_1 : input_net_transition;\n"
      "    variable_2 : total_output_net_capacitance;\n"
      "    index_1 (\"10.0, 100.0\");\n"
      "    index_2 (\"0.001, 0.050\");\n"
      "  }\n"
      "  lu_table_template (chk_2x2) {\n"
      "    variable_1 : related_pin_transition;\n"
      "    variable_2 : constrained_pin_transition;\n"
      "    index_1 (\"10.0, 100.0\");\n"
      "    index_2 (\"10.0, 100.0\");\n"
      "  }\n"
      "  cell (BUFX1) {\n"
      "    area : 0.40; cell_leakage_power : 10.0;\n"
      "    pin (A) { direction : input; capacitance : 0.004; max_transition : 300.0; }\n"
      "    pin (Y) { direction : output; function : \"A\"; max_capacitance : 0.100; max_transition : 300.0;\n"
      "      timing () { related_pin : \"A\"; timing_sense : positive_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(40) + ", " + d(120) + "\", \"" + d(60) + ", " + d(160) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(38) + ", " + d(116) + "\", \"" + d(58) + ", " + d(156) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(20) + ", " + d(90) + "\", \"" + d(35) + ", " + d(120) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(18) + ", " + d(86) + "\", \"" + d(33) + ", " + d(116) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (BUFX2) {\n"
      "    area : 0.80; cell_leakage_power : 25.0;\n"
      "    pin (A) { direction : input; capacitance : 0.008; max_transition : 300.0; }\n"
      "    pin (Y) { direction : output; function : \"A\"; max_capacitance : 0.250; max_transition : 300.0;\n"
      "      timing () { related_pin : \"A\"; timing_sense : positive_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(25) + ", " + d(65) + "\", \"" + d(38) + ", " + d(85) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(24) + ", " + d(62) + "\", \"" + d(36) + ", " + d(82) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(14) + ", " + d(50) + "\", \"" + d(22) + ", " + d(68) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(13) + ", " + d(48) + "\", \"" + d(21) + ", " + d(64) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (INVX1) {\n"
      "    area : 0.40; cell_leakage_power : 8.0;\n"
      "    pin (A) { direction : input; capacitance : 0.003; max_transition : 300.0; }\n"
      "    pin (Y) { direction : output; function : \"!A\"; max_capacitance : 0.100; max_transition : 300.0;\n"
      "      timing () { related_pin : \"A\"; timing_sense : negative_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(30) + ", " + d(90) + "\", \"" + d(45) + ", " + d(120) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(28) + ", " + d(86) + "\", \"" + d(43) + ", " + d(116) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(16) + ", " + d(70) + "\", \"" + d(28) + ", " + d(95) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(15) + ", " + d(66) + "\", \"" + d(26) + ", " + d(90) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (NAND3X1) {\n"
      "    area : 0.80; cell_leakage_power : 16.0;\n"
      "    pin (A) { direction : input; capacitance : 0.004; max_transition : 300.0; }\n"
      "    pin (B) { direction : input; capacitance : 0.004; max_transition : 300.0; }\n"
      "    pin (C) { direction : input; capacitance : 0.004; max_transition : 300.0; }\n"
      "    pin (Y) { direction : output; function : \"!(A & B & C)\"; max_capacitance : 0.120; max_transition : 300.0;\n"
      "      timing () { related_pin : \"A\"; timing_sense : negative_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(45) + ", " + d(130) + "\", \"" + d(65) + ", " + d(170) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(50) + ", " + d(140) + "\", \"" + d(70) + ", " + d(180) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(22) + ", " + d(95) + "\", \"" + d(36) + ", " + d(125) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(24) + ", " + d(100) + "\", \"" + d(38) + ", " + d(130) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (DFFX1) {\n"
      "    area : 1.60; cell_leakage_power : 40.0;\n"
      "    ff (IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; }\n"
      "    pin (CK) { direction : input; clock : true; capacitance : 0.006; rise_capacitance : 0.006; fall_capacitance : 0.007; }\n"
      "    pin (D) { direction : input; capacitance : 0.004;\n"
      "      timing () { related_pin : \"CK\"; timing_type : setup_rising;\n"
      "        rise_constraint (chk_2x2) { values (\"25.0, 30.0\", \"30.0, 35.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"25.0, 30.0\", \"30.0, 35.0\"); }\n"
      "      }\n"
      "      timing () { related_pin : \"CK\"; timing_type : hold_rising;\n"
      "        rise_constraint (chk_2x2) { values (\"40.0, 45.0\", \"45.0, 50.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"40.0, 45.0\", \"45.0, 50.0\"); }\n"
      "      }\n"
      "    }\n"
      "    pin (Q) { direction : output; function : \"IQ\"; max_capacitance : 0.150; max_transition : 300.0;\n"
      "      timing () { related_pin : \"CK\"; timing_sense : non_unate; timing_type : rising_edge;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(60) + ", " + d(130) + "\", \"" + d(80) + ", " + d(160) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(58) + ", " + d(126) + "\", \"" + d(78) + ", " + d(156) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(20) + ", " + d(80) + "\", \"" + d(32) + ", " + d(110) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(19) + ", " + d(78) + "\", \"" + d(31) + ", " + d(106) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (ICGX0P5) {\n"
      "    area : 1.20; cell_leakage_power : 20.0;\n"
      "    clock_gating_integrated_cell : \"latch_posedge\";\n"
      "    latch (IQ, IQN) { enable : \"!CK\"; data_in : \"E\"; }\n"
      "    pin (CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.005; }\n"
      "    pin (E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.004;\n"
      "      timing () { related_pin : \"CK\"; timing_type : setup_rising;\n"
      "        rise_constraint (chk_2x2) { values (\"20.0, 25.0\", \"25.0, 30.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"20.0, 25.0\", \"25.0, 30.0\"); }\n"
      "      }\n"
      "      timing () { related_pin : \"CK\"; timing_type : hold_rising;\n"
      "        rise_constraint (chk_2x2) { values (\"10.0, 12.0\", \"12.0, 15.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"10.0, 12.0\", \"12.0, 15.0\"); }\n"
      "      }\n"
      "    }\n"
      "    pin (ECK) { direction : output; clock_gate_out_pin : true; function : \"(CK & IQ)\"; max_capacitance : 0.060; max_transition : 300.0;\n"
      "      timing () { related_pin : \"CK\"; timing_sense : positive_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(50) + ", " + d(140) + "\", \"" + d(70) + ", " + d(180) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(48) + ", " + d(136) + "\", \"" + d(68) + ", " + d(176) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(25) + ", " + d(95) + "\", \"" + d(40) + ", " + d(130) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(24) + ", " + d(92) + "\", \"" + d(38) + ", " + d(126) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (ICGX4) {\n"
      "    area : 2.40; cell_leakage_power : 55.0;\n"
      "    clock_gating_integrated_cell : \"latch_posedge\";\n"
      "    latch (IQ, IQN) { enable : \"!CK\"; data_in : \"E\"; }\n"
      "    pin (CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.012; }\n"
      "    pin (E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.005;\n"
      "      timing () { related_pin : \"CK\"; timing_type : setup_rising;\n"
      "        rise_constraint (chk_2x2) { values (\"20.0, 25.0\", \"25.0, 30.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"20.0, 25.0\", \"25.0, 30.0\"); }\n"
      "      }\n"
      "      timing () { related_pin : \"CK\"; timing_type : hold_rising;\n"
      "        rise_constraint (chk_2x2) { values (\"10.0, 12.0\", \"12.0, 15.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"10.0, 12.0\", \"12.0, 15.0\"); }\n"
      "      }\n"
      "    }\n"
      "    pin (ECK) { direction : output; clock_gate_out_pin : true; function : \"(CK & IQ)\"; max_capacitance : 0.180; max_transition : 300.0;\n"
      "      timing () { related_pin : \"CK\"; timing_sense : positive_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(30) + ", " + d(75) + "\", \"" + d(42) + ", " + d(98) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(28) + ", " + d(72) + "\", \"" + d(40) + ", " + d(94) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(14) + ", " + d(48) + "\", \"" + d(22) + ", " + d(66) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(13) + ", " + d(46) + "\", \"" + d(21) + ", " + d(64) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (ICGNX0P5) {\n"
      "    area : 1.20; cell_leakage_power : 20.0;\n"
      "    clock_gating_integrated_cell : \"latch_negedge\";\n"
      "    latch (IQ, IQN) { enable : \"CKN\"; data_in : \"E\"; }\n"
      "    pin (CKN) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.005; }\n"
      "    pin (E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.004;\n"
      "      timing () { related_pin : \"CKN\"; timing_type : setup_falling;\n"
      "        rise_constraint (chk_2x2) { values (\"20.0, 25.0\", \"25.0, 30.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"20.0, 25.0\", \"25.0, 30.0\"); }\n"
      "      }\n"
      "      timing () { related_pin : \"CKN\"; timing_type : hold_falling;\n"
      "        rise_constraint (chk_2x2) { values (\"10.0, 12.0\", \"12.0, 15.0\"); }\n"
      "        fall_constraint (chk_2x2) { values (\"10.0, 12.0\", \"12.0, 15.0\"); }\n"
      "      }\n"
      "    }\n"
      "    pin (ECK) { direction : output; clock_gate_out_pin : true; function : \"(CKN | !IQ)\"; max_capacitance : 0.060; max_transition : 300.0;\n"
      "      timing () { related_pin : \"CKN\"; timing_sense : positive_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(50) + ", " + d(140) + "\", \"" + d(70) + ", " + d(180) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(48) + ", " + d(136) + "\", \"" + d(68) + ", " + d(176) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(25) + ", " + d(95) + "\", \"" + d(40) + ", " + d(130) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(24) + ", " + d(92) + "\", \"" + d(38) + ", " + d(126) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "}\n";
  // Give all three NAND inputs identical negative-unate timing tables.
  const auto first = s.find("      timing ()", s.find("cell (NAND3X1)"));
  const auto end = s.find("    }\n  }\n", first);
  auto arc = s.substr(first, end - first);
  const auto related = arc.find("\"A\"") + 1;
  for (char input : {'B', 'C'}) {
    arc[related] = input;
    s.insert(end, arc);
  }
  return s;
}

const char* kDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN ista_inc_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 1000 1000 N DO 80 BY 1 STEP 200 0 ;
ROW ROW_1 core 1000 2000 FS DO 80 BY 1 STEP 200 0 ;
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 1000 ) N ;
  - in0 + NET in0 + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
  - out0 + NET out0 + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 2000 ) N ;
END PINS
COMPONENTS 6 ;
  - u_ff1 DFFX1 + PLACED ( 2000 1000 ) N ;
  - u_b1 BUFX1 + PLACED ( 4000 1000 ) N ;
  - u_inv1 INVX1 + PLACED ( 6000 1000 ) N ;
  - u_inv2 INVX1 + PLACED ( 8000 1000 ) N ;
  - u_b2 BUFX1 + PLACED ( 10000 1000 ) N ;
  - u_ff2 DFFX1 + PLACED ( 12000 1000 ) N ;
END COMPONENTS
NETS 7 ;
  - clk ( PIN clk ) ( u_ff1 CK ) ( u_ff2 CK ) + USE CLOCK ;
  - in0 ( PIN in0 ) ( u_ff1 D ) + USE SIGNAL ;
  - n1 ( u_ff1 Q ) ( u_b1 A ) + USE SIGNAL ;
  - n2 ( u_b1 Y ) ( u_inv1 A ) + USE SIGNAL ;
  - n3 ( u_inv1 Y ) ( u_inv2 A ) + USE SIGNAL ;
  - n4 ( u_inv2 Y ) ( u_b2 A ) + USE SIGNAL ;
  - n5 ( u_b2 Y ) ( u_ff2 D ) + USE SIGNAL ;
  - out0 ( u_ff2 Q ) ( PIN out0 ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF";

const char* kSdc = R"SDC(
create_clock -name core_clk -period 250.0 [get_ports clk]
set_input_delay -clock core_clk 10.0 [get_ports in0]
set_input_transition 20.0 [get_ports in0]
set_output_delay -clock core_clk 15.0 [get_ports out0]
set_load 0.010 [get_ports out0]
)SDC";

const char* kMixedDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN tagged ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 1000 1000 N DO 80 BY 1 STEP 200 0 ;
PINS 4 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 1000 ) N ;
  - p1 + NET p1 + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
  - p2 + NET p2 + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 3000 ) N ;
  - y + NET y + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 2000 ) N ;
END PINS
COMPONENTS 5 ;
  - launch DFFX1 + PLACED ( 2000 1000 ) N ;
  - mix NAND3X1 + PLACED ( 4000 1000 ) N ;
  - buf BUFX1 + PLACED ( 6000 1000 ) N ;
  - capture DFFX1 + PLACED ( 8000 1000 ) N ;
  - gate ICGX0P5 + PLACED ( 10000 1000 ) N ;
END COMPONENTS
NETS 6 ;
  - clk ( PIN clk ) ( launch CK ) ( capture CK ) ( gate CK ) + USE CLOCK ;
  - p1 ( PIN p1 ) ( launch D ) ( mix A ) + USE SIGNAL ;
  - p2 ( PIN p2 ) ( mix B ) + USE SIGNAL ;
  - q ( launch Q ) ( mix C ) + USE SIGNAL ;
  - n ( mix Y ) ( buf A ) + USE SIGNAL ;
  - y ( buf Y ) ( PIN y ) ( capture D ) ( gate E ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF";

// The fixture Liberty uses ps.
const char* kMixedSdc = R"SDC(
create_clock -name core -period 10000 [get_ports clk]
set_input_delay -clock core 6000 [get_ports {p1 p2}]
set_output_delay -clock core 6000 [get_ports y]
set_clock_uncertainty -setup 200 [get_clocks core]
set_clock_uncertainty -hold 100 [get_clocks core]
set_multicycle_path 4 -setup -end -from [all_inputs] -to [all_outputs]
set_multicycle_path 3 -hold -end -from [all_inputs] -to [all_outputs]
)SDC";

const char* kCombDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN comb ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 1000 1000 N DO 80 BY 1 STEP 200 0 ;
PINS 2 ;
  - a + NET a + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
  - z + NET z + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 2000 ) N ;
END PINS
COMPONENTS 1 ;
  - buf BUFX1 + PLACED ( 4000 1000 ) N ;
END COMPONENTS
NETS 2 ;
  - a ( PIN a ) ( buf A ) + USE SIGNAL ;
  - z ( buf Y ) ( PIN z ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF";

using ieco::CornerMode;
using ieco::RiseFall;
using ieco::TrialAccuracy;
using Kind = ista::ExceptionObjectType;
using Type = ista::TimingExceptionType;
constexpr auto late = CornerMode::kLate;
constexpr auto early = CornerMode::kEarly;
constexpr auto rise = RiseFall::kRise;

void nearNs(float actual_s, double expected_ns, const std::string& message) {
  check(std::abs(actual_s * 1e9 - expected_ns) < 1e-4,
        message + " expected " + std::to_string(expected_ns) + " ns, got " + std::to_string(actual_s * 1e9));
}

ieco::PinId outputPin(ieco::DesignView& design, const std::string& name) {
  for (auto pin : design.netPins(design.findNet(name)))
    if (design.pinIsIoPort(pin)) return pin;
  throw std::runtime_error("missing port " + name);
}

ista::TimingException exception(Type type, const std::string& from, const std::string& to, double delay = 0) {
  ista::TimingException ex;
  ex.set_type(type);
  ex.set_from_objects({{Kind::kPort, from}});
  ex.set_to_objects({{Kind::kPort, to}});
  ex.set_delay(delay);
  return ex;
}

void testMixed(ieco::DesignView& design, ieco::TimingView& timing) {
  const auto y = outputPin(design, "y");
  const auto p1 = design.netDriverPin(design.findNet("p1"));
  const auto p2 = design.netDriverPin(design.findNet("p2"));
  const auto d = design.findInstPin(design.findInst("capture"), "D");
  const auto q = design.findInstPin(design.findInst("launch"), "Q");
  const auto enable = design.findInstPin(design.findInst("gate"), "E");
  const auto buf = design.findInst("buf");
  const auto baseline = timing.globalMetricsDetailed();
  const auto groups = timing.groupMetrics();
  const auto pins = timing.measuredEndpointPins();
  check(baseline.valid && baseline.raw_setup_wns > 0 && baseline.raw_hold_wns > 0 &&
            baseline.metrics.setup_wns == 0 && baseline.metrics.hold_wns == 0, "positive raw WNS");
  check(groups.valid && groups.reg2reg.measured_setup_endpoints == 1 &&
            groups.reg2icg.measured_setup_endpoints == 1 && groups.io.measured_setup_endpoints == 4,
        "mixed endpoints must participate in every applicable group");
  check(pins.setup.size() == 4 && pins.hold == pins.setup &&
            pins.setup.size() == baseline.measured_setup_endpoints && pins.hold.size() == baseline.measured_hold_endpoints &&
            std::is_sorted(pins.setup.begin(), pins.setup.end()) &&
            std::adjacent_find(pins.setup.begin(), pins.setup.end()) == pins.setup.end() &&
            std::all_of(pins.setup.begin(), pins.setup.end(), [&](auto pin) { return design.isPinAlive(pin); }),
        "measured pins must be sorted, live and unique");
  const auto path = timing.pinWorstPathTiming(y, late);
  nearNs(path.required_s, 3.8, "reg2out setup");
  check(path.arrival_s < 1e-9 && path.slack_s > 0 && path.slack_s == timing.pinWorstSlack(y, late) &&
            timing.pinArrival(y, late, rise) > 6e-9, "reg2out must win over a later multicycle PI arrival");
  nearNs(timing.pinRequired(y, early, rise), -5.9, "output hold uncertainty");
  check(timing.pinRequired(d, early, rise) > 0.13e-9f && timing.pinRequired(d, early, rise) < 0.16e-9f,
        "hold check must include 100 ps uncertainty");
  const auto ends = timing.findPathEnds(late, 20);
  check(std::count_if(ends.begin(), ends.end(), [&](const auto& end) {
    return end.endpoint_pin == y && end.path_pins.front() == q && end.slack_s > 0;
  }) == 2, "both output transitions must backtrack to the register");

  {
    ieco::EcoTransaction tx(design);
    ieco::TimingView::TrialScope scope(timing, std::span<const ieco::InstId>(&buf, 1));
    check(design.replaceMaster(buf, design.findMaster("BUFX2")), "mixed trial resize");
    const auto local = scope.evaluateTrialDetailed(TrialAccuracy::kLocalProjection);
    check(local.valid && local.actual_accuracy == TrialAccuracy::kLocalProjection &&
              !local.complete_requireds && !local.complete_drv && local.raw_setup_wns == local.metrics.setup_wns &&
              local.raw_hold_wns == local.metrics.hold_wns && !timing.groupMetrics().valid &&
              timing.measuredEndpointPins().setup.empty() && timing.measuredEndpointPins().hold.empty(),
          "local projection coverage");
    const auto full = scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
    check(full.valid && full.actual_accuracy == TrialAccuracy::kFullIncremental &&
              full.complete_requireds && full.complete_drv && full.raw_setup_wns > baseline.raw_setup_wns &&
              full.raw_reg2reg_setup_wns > baseline.raw_reg2reg_setup_wns &&
              full.raw_reg2icg_setup_wns > baseline.raw_reg2icg_setup_wns &&
              timing.groupMetrics().valid && timing.measuredEndpointPins().setup == pins.setup,
          "full trial must measure positive raw improvement");
    tx.rollback();
  }
  const auto restored = timing.globalMetricsDetailed();
  check(restored.raw_setup_wns == baseline.raw_setup_wns && restored.raw_hold_wns == baseline.raw_hold_wns &&
            timing.pinWorstPathTiming(y, late).arrival_s == path.arrival_s &&
            timing.groupMetrics().reg2reg.raw_setup_wns == groups.reg2reg.raw_setup_wns,
        "full rollback drift");

  auto& sdc = STADM.getDatabase().sdc();
  auto& exceptions = sdc.get_path_exception_list();
  auto skip_reg = exception(Type::kFalsePath, "", "y");
  skip_reg.set_from_objects({{Kind::kPin, "launch:Q"}});
  exceptions.push_back(skip_reg);
  timing.syncFromAuthoritativeSta();
  nearNs(timing.pinWorstPathTiming(y, late).required_s, 33.8, "PI multicycle setup");
  nearNs(timing.pinWorstPathTiming(y, early).required_s, -5.9, "hold cancels setup multicycle");

  auto& port = sdc.get_port_constraint_map().at("p2");
  auto delays = port.get_input_delay_list();
  for (auto& delay : delays) delay.set_delay(12);
  port.set_input_delays(delays, false);
  timing.syncFromAuthoritativeSta();
  const auto negative = timing.globalMetricsDetailed();
  const auto mixed = timing.groupMetrics();
  check(mixed.io.raw_setup_wns < 0 && mixed.reg2reg.raw_setup_wns > 0 && mixed.reg2icg.raw_setup_wns > 0 &&
            mixed.io.setup_violating_endpoints == 2 && negative.measured_setup_endpoints == 4,
        "PI violations must not pollute register groups");
  nearNs(negative.metrics.setup_tns, (timing.pinWorstSlack(d, late) + timing.pinWorstSlack(enable, late)) * 1e9,
         "global TNS counts each mixed endpoint once");

  // Both starts match both selectors through the clock. Only specificity
  // separates the tags. The earlier p1 arrival has the tighter budget.
  auto p1_budget = exception(Type::kMaxDelay, "p1", "y", 11);
  p1_budget.set_from_objects({{Kind::kPort, "p1"}, {Kind::kClock, "core"}});
  auto p2_budget = exception(Type::kMaxDelay, "p2", "y", 22);
  p2_budget.set_from_objects({{Kind::kPort, "p2"}, {Kind::kClock, "core"}});
  exceptions.push_back(p1_budget);
  exceptions.push_back(p2_budget);
  timing.syncFromAuthoritativeSta();
  nearNs(timing.pinWorstPathTiming(y, late).required_s, 4.8, "specificity class for p1");
  check(timing.pinWorstPathTiming(y, late).arrival_s < 7e-9, "p1 specificity lost at reconvergence");
  exceptions.pop_back();
  exceptions.pop_back();
  exceptions.push_back(exception(Type::kFalsePath, "p2", "y"));
  auto general = exception(Type::kMaxDelay, "", "y", 7);
  general.set_from_objects({{Kind::kClock, "core"}});
  exceptions.push_back(general);
  auto specific = exception(Type::kMaxDelay, "p1", "y", 13);
  specific.set_ignore_clock_latency(true);
  ista::TimingExceptionThrough first, second;
  first.set_objects({{Kind::kPin, "mix:A"}});
  second.set_objects({{Kind::kCell, "buf"}});
  specific.set_through_list({first, second});
  exceptions.push_back(specific);
  exceptions.push_back(exception(Type::kMinDelay, "p1", "y", 11));
  timing.syncFromAuthoritativeSta();
  nearNs(timing.pinWorstPathTiming(y, late).required_s, 7, "ordered through, concrete beats clock selector");
  nearNs(timing.pinWorstPathTiming(y, early).required_s, 5.1, "explicit min delay with uncertainty");
  check(timing.pinWorstPathTiming(y, late).arrival_s < 7e-9 && timing.pinArrival(y, late, rise) > 12e-9,
        "false-pathed p2 must not erase p1");
  exceptions[exceptions.size() - 2].set_through_list({second, first});
  timing.syncFromAuthoritativeSta();
  nearNs(timing.pinWorstPathTiming(y, late).required_s, 0.8, "reversed through must not match");
  // A through selector on a trial-only cell must produce a new state at y.
  // No matching frozen required exists, so the local request must escalate.
  second.set_objects({{Kind::kCell, "eco_buf"}});
  ista::TimingExceptionThrough trial_net;
  trial_net.set_objects({{Kind::kNet, "eco_net"}});
  exceptions[exceptions.size() - 2].set_through_list({first, second, trial_net});
  timing.syncFromAuthoritativeSta();
  const auto before = timing.globalMetricsDetailed();
  const auto in = design.findInstPin(buf, "A");
  const auto n = design.findNet("n");
  {
    ieco::EcoTransaction tx(design);
    ieco::TimingView::TrialScope scope(timing, std::span<const ieco::InstId>(&buf, 1));
    const auto inserted = design.createInst("eco_buf", design.findMaster("BUFX1"), {5000, 1000});
    const auto wire = design.createNet("eco_net");
    check(design.disconnectPin(in) && design.connectPin(design.findInstPin(inserted, "A"), n) &&
              design.connectPin(design.findInstPin(inserted, "Y"), wire) && design.connectPin(in, wire),
          "insert through buffer");
    const auto trial = scope.evaluateTrialDetailed(TrialAccuracy::kLocalProjection);
    check(trial.actual_accuracy == TrialAccuracy::kFullIncremental && trial.complete_requireds && trial.complete_drv,
          "unseen boundary tag must escalate");
    nearNs(timing.pinWorstPathTiming(y, late).required_s, 7, "through new cell");
    tx.rollback();
  }
  check(design.pinNet(in) == n && timing.globalMetricsDetailed().raw_setup_wns == before.raw_setup_wns,
        "structural trial rollback");
  nearNs(timing.pinWorstPathTiming(y, late).required_s, 0.8, "restored through state");
  exceptions.push_back(exception(Type::kFalsePath, "p1", "y"));
  timing.syncFromAuthoritativeSta();
  check(!std::isfinite(timing.pinWorstSlack(y, late)) && !std::isfinite(timing.pinWorstSlack(y, early)) &&
            timing.measuredEndpointPins().setup.size() == 3, "false endpoints must be unmeasured");
  check(std::isfinite(timing.pinWorstSlack(p1, late)) && std::isfinite(timing.pinWorstSlack(p2, late)),
        "per-output false paths must preserve other fanouts");
}

void testCombinational(ieco::DesignView& design, ieco::TimingView& timing) {
  const auto z = outputPin(design, "z");
  check(timing.primaryClockPeriod() == 0 && std::isfinite(timing.pinArrival(z, late, rise)) &&
            !std::isfinite(timing.pinWorstSlack(z, late)) && timing.measuredEndpointPins().setup.empty(),
        "clockless fallback must not invent setup");
  auto& list = STADM.getDatabase().sdc().get_path_exception_list();
  list.push_back(exception(Type::kMaxDelay, "a", "z", 0.5));
  list.push_back(exception(Type::kMinDelay, "a", "z", 0.02));
  STADM.getDatabase().sdc().markChanged();
  timing.updateIncremental();
  nearNs(timing.pinWorstPathTiming(z, late).required_s, 0.5, "clockless max delay");
  nearNs(timing.pinWorstPathTiming(z, early).required_s, 0.02, "clockless min delay");
  check(timing.globalMetricsDetailed().valid, "explicit clockless delay must be measured");

  // Two virtual clocks launch and capture on the same ports. Cross-domain
  // paths are disabled. The earlier arrival on fast wins on setup slack.
  list.clear();
  auto& sdc = STADM.getDatabase().sdc();
  auto& ports = sdc.get_port_constraint_map();
  const auto mode = ista::AnalysisType::kMax;
  for (const std::string name : {"slow", "fast"}) {
    const bool fast = name == "fast";
    auto& clock = sdc.get_clock_map()[name];
    clock.set_clock_name(name);
    clock.set_period(fast ? 4 : 20);
    clock.set_waveform(fast ? std::vector<double>{0, 2} : std::vector<double>{0, 10});
    clock.set_source_latency(mode, ista::clockVariation(mode), ista::TransType::kRise, 0.3);
    clock.set_network_latency(mode, ista::TransType::kRise, 0.4);
    ista::TimingIoDelay delay;
    delay.set_clock_name(name);
    delay.set_delay(fast ? 1 : 8);
    delay.set_source_latency_included(!fast);
    delay.set_network_latency_included(!fast);
    ports["a"].set_input_delays({delay}, true);
    delay.set_delay(fast ? 0.5 : 2);
    ports["z"].set_output_delays({delay}, true);
  }
  auto& relation = sdc.get_clock_group_list().emplace_back();
  relation.set_groups({{"slow"}, {"fast"}});
  auto& pair = sdc.get_clock_uncertainty_list().emplace_back();
  pair.set_from_clocks({"fast"});
  pair.set_to_clocks({"fast"});
  pair.set_value(0.2);
  timing.syncFromAuthoritativeSta();
  const auto input = design.netDriverPin(design.findNet("a"));
  nearNs(timing.pinArrival(input, late, rise), 8, "included source and network latency");
  nearNs(timing.pinWorstPathTiming(input, late).arrival_s, 1.7, "fast launch latency");
  nearNs(timing.pinWorstPathTiming(z, late).required_s, 3.3, "pair uncertainty and clock groups");
  check(timing.pinClockDomainId(input, late) == timing.pinClockDomainId(z, late) &&
            timing.pinClockDomainId(z, late) != 0 && !std::isfinite(timing.pinSlack(z, late, RiseFall::kFall)),
        "consistent clock domain and edge-specific output coverage");
}

void checkClockGateAndLatchSlew(const ieco::DesignView& dv, ieco::TimingView& tv) {
  const auto gate = dv.findInst("u_table");
  const auto ck = dv.findInstPin(gate, "CK");
  const auto eck = dv.findInstPin(gate, "ECK");
  const auto latch = dv.findInst("u_latch_nochk");
  const auto d = dv.findInstPin(latch, "D");
  const auto q = dv.findInstPin(latch, "Q");
  ieco::NetRcTree load;
  load.net = dv.findNet("buffered");
  load.node_pins = {dv.netDriverPin(load.net), ck, d};
  load.node_cap_f = {0.0, 10e-15, 0.0};
  load.segments = {{0, 1, 0.0, 0.0}, {0, 2, 0.0, 0.0}};
  tv.setNetRcTree(load);
  tv.setPropagatedClock(true);
  tv.updateIncremental();  // Rebuild topology and run full propagation.
  check(dv.pinNet(ck) == load.net && !tv.isClockNet(load.net) && !tv.isClockNet(dv.pinNet(eck)),
        "statetable ICG must be outside the propagated SDC clock tree");

  check(dv.pinNet(d) == load.net && !tv.isStartpointPin(q), "unchecked latch must have a data path without a launch seed");
  auto check_latch_slack = [&]() {
    // The downstream u_ff_clk/D setup check must propagate back through Q to D.
    const float slack = tv.pinSlack(d, late, rise);
    check(std::isfinite(slack) && std::abs(slack - tv.pinSlack(q, late, rise)) < 1e-12f,
          "setup slack must propagate through the transparent latch");
  };
  // BUFX1 slew increases with load. Both CK->ECK and D->Q pass the input slew through unchanged.
  auto check_slew = [&](ieco::PinId from, ieco::PinId to, const std::string& path) {
    const float input = tv.pinSlew(from, late, rise);
    const float output = tv.pinSlew(to, late, rise);
    check(std::isfinite(output) && output > 0 && std::abs(output - input) < 1e-12f,
          path + " output slew must track its input");
    return output;
  };
  const float initial_gate = check_slew(ck, eck, "full u_table/ECK");
  const float initial_latch = check_slew(d, q, "full u_latch_nochk/Q");
  check_latch_slack();
  load.node_cap_f[1] = 45e-15;
  tv.setNetRcTree(load);
  tv.updateIncremental();
  check(check_slew(ck, eck, "incremental u_table/ECK") > initial_gate + 10e-12f,
        "increasing upstream load must increase u_table/ECK slew");
  check(check_slew(d, q, "incremental u_latch_nochk/Q") > initial_latch + 10e-12f,
        "increasing upstream load must increase u_latch_nochk/Q slew");
  check_latch_slack();
  tv.setPropagatedClock(false);
  tv.updateIncremental();
}

std::string feedbackLef() {
  std::string lef;
  for (const std::string name : {"CLOCKED_LATCH", "TRANSPARENT_LATCH", "LAT_BOTH", "LAT_MIN_ONLY",
                                 "LAT_NEG_SENSE", "LAT_RISE_ONLY", "MIXED_FF", "FF_LAUNCH",
                                 "DUAL_EDGE", "NO_DELAY", "RISE_LAUNCH", "MULTI_HOLD", "MULTI_AUX"}) {
    lef += "MACRO " + name + R"LEF(
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END D
  PIN AUX DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END AUX
  PIN CTRL DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END CTRL
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.9 0.1 1.0 0.2 ; END END Q
END )LEF" + name + "\n";
  }
  return lef + R"LEF(MACRO MULTI_LATCH
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END D
  PIN S DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END S
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.3 0.2 0.4 ; END END Q
  PIN Q2 DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.3 0.4 0.4 ; END END Q2
  PIN AUX DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.3 0.6 0.4 ; END END AUX
END MULTI_LATCH
)LEF";
}

std::string cornerCells(bool min_corner) {
  using namespace ieco::test;
  std::string lib;
  for (const std::string name : {"LAT_BOTH", "LAT_MIN_ONLY", "LAT_NEG_SENSE", "LAT_RISE_ONLY", "MIXED_FF", "FF_LAUNCH"}) {
    const bool mixed = name == "MIXED_FF";
    const bool launch = name == "FF_LAUNCH";
    lib += "  cell (" + name + ") {\n";
    lib += mixed || launch ? "    ff (IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; }\n"
                           : "    latch (IQ, IQN) { enable : \"CK\"; data_in : \"D\"; }\n";
    lib += R"LIB(    pin (CK) { direction : input; clock : true; }
    pin (AUX) { direction : input; }
    pin (CTRL) { direction : input; }
    pin (D) { direction : input;
)LIB";
    if (mixed) {
      const std::string type = min_corner ? "removal_rising" : "setup_rising";
      const std::string row = min_corner ? "\"180, 180\"" : "\"15, 15\"";
      lib += "      timing () { related_pin : \"CK\"; timing_type : " + type + ";\n"
             "        rise_constraint (check_lut) { values (" + row + ", " + row + "); }\n      }\n";
    } else {
      lib += checkConstraints("setup_rising") + checkConstraints("hold_rising");
    }
    lib += "    }\n    pin (Q) { direction : output; function : \"IQ\";\n";
    if (launch) {
      lib += checkTimingArc("CK", "rising_edge");
    } else if (!mixed && (min_corner || name != "LAT_MIN_ONLY")) {
      auto arc = checkTimingArc("D", "combinational", 20, name != "LAT_RISE_ONLY");
      if (min_corner && name == "LAT_NEG_SENSE")
        arc.replace(arc.find("positive_unate"), std::string("positive_unate").size(), "negative_unate");
      lib += arc;
    }
    lib += "    }\n  }\n";
  }
  return lib;
}

std::string feedbackLib(bool partial_min = false) {
  using namespace ieco::test;
  std::string lib;
  for (bool clocked : {true, false}) {
    lib += clocked ? "  cell (CLOCKED_LATCH) {\n" : "  cell (TRANSPARENT_LATCH) {\n";
    lib += clocked ? "    latch (IQ, IQN) { enable : \"CK\"; data_in : \"D\"; }\n"
                   : "    latch (IQ, IQN) { enable : \"CK\"; data_in : \"D | AUX\"; }\n";
    lib += R"LIB(    pin (CK) { direction : input; clock : true; }
    pin (AUX) { direction : input; }
    pin (CTRL) { direction : input; }
    pin (D) { direction : input; capacitance : 0.002;
)LIB";
    if (clocked) lib += checkConstraints("setup_rising") + checkConstraints("hold_rising");
    lib += "    }\n    pin (Q) { direction : output; function : \"IQ\";\n";
    if (partial_min && clocked) {
      lib += R"LIB(      timing () { related_pin : "D"; timing_type : combinational;
        rise_transition (scalar) { values ("10"); }
        fall_transition (scalar) { values ("10"); }
      }
      timing () { related_pin : "CK"; timing_type : rising_edge; timing_sense : non_unate;
        cell_rise (scalar) { values ("70"); }
        cell_fall (scalar) { values ("70"); }
      }
)LIB";
    } else {
      lib += checkTimingArc("D", "combinational");
      lib += clocked ? checkTimingArc("CK", "rising_edge")
                     : checkTimingArc("AUX", "combinational") + checkTimingArc("CTRL", "combinational");
    }
    lib += "    }\n  }\n";
  }
  lib += R"LIB(  cell (MULTI_LATCH) {
    latch (IQ, IQN) { enable : "CK"; data_in : "D"; }
    latch (JQ, JQN) { enable : "D"; data_in : "S"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (S) { direction : input; }
)LIB";
  for (const auto& [pin, fn] : {std::pair{"Q", "IQ"}, std::pair{"Q2", "JQ"}, std::pair{"AUX", "D & S"}}) {
    lib += std::string("    pin (") + pin + ") { direction : output; function : \"" + fn + "\";\n";
    lib += checkTimingArc("D", "combinational") + "    }\n";
  }
  return lib + "  }\n";
}

void checkMultiOutputLatch(ieco::DesignView& dv, ieco::TimingView& tv) {
  const auto tx = dv.beginTransaction();
  const auto inst = dv.createInst("multi", dv.findMaster("MULTI_LATCH"), {7000, 0});
  const auto d = dv.findInstPin(inst, "D");
  check(dv.connectPin(d, dv.findNet("din")) && dv.connectPin(dv.findInstPin(inst, "CK"), dv.findNet("clk")),
        "wire multi-output latch");
  for (const std::string out : {"Q", "Q2", "AUX"})
    check(dv.connectPin(dv.findInstPin(inst, out), dv.createNet("multi_" + out)), "wire multi/" + out);
  check(tv.attachFromCurrentIsta(), "attach multi-output latch");
  for (const std::string out : {"Q", "Q2", "AUX"}) {
    const auto pin = dv.findInstPin(inst, out);
    const auto arcs = tv.pinFaninArcs(pin);
    check(arcs.size() == 1 && arcs.front().from_pin == d && !tv.isStartpointPin(pin), "load D -> " + out);
    check(arcs.front().is_combinational == (out == "AUX"), "unexpected combinational flag on D -> " + out);
    for (auto mode : {late, early}) {
      for (auto rf : {RiseFall::kRise, RiseFall::kFall}) {
        check(std::isfinite(tv.pinArrival(pin, mode, rf)) == (out != "Q2"),
              "unexpected data propagation on D -> " + out);
      }
    }
  }
  tv.detach();
  dv.rollbackTransaction(tx);
}

void checkLatchFeedback(ieco::DesignView& dv, ieco::TimingView& tv, bool clocked) {
  const auto tx = dv.beginTransaction();
  const std::string prefix = clocked ? "LATCH_" : "LATCH_NOCHK_";
  const auto master = dv.findMaster(clocked ? "CLOCKED_LATCH" : "TRANSPARENT_LATCH");
  // Allocate B first so the deterministic cut by name differs from a cut by pin ID.
  const auto b = dv.createInst(prefix + "B", master, {9000, 0});
  const auto a = dv.createInst(prefix + "A", master, {7000, 0});
  const auto qa = dv.findInstPin(a, "Q"), qb = dv.findInstPin(b, "Q");
  const auto da = dv.findInstPin(a, "D"), db = dv.findInstPin(b, "D");
  const auto sink = dv.findInstPin(dv.findInst("u_ff_a"), "D");
  const auto na = dv.createNet("feedback_a"), nb = dv.createNet("feedback_b");
  check(dv.connectPin(qa, na) && dv.connectPin(db, na) && dv.connectPin(qb, nb) &&
            dv.connectPin(da, nb) && dv.connectPin(sink, nb), "wire latch feedback and downstream FF");
  for (auto inst : {a, b}) {
    check(dv.connectPin(dv.findInstPin(inst, "CK"), dv.findNet("clk")) &&
              dv.connectPin(dv.findInstPin(inst, "AUX"), dv.findNet("din")) &&
              dv.connectPin(dv.findInstPin(inst, "CTRL"), dv.findNet("ctrl")), "wire latch inputs");
  }
  check(tv.attachFromCurrentIsta(), "attach " + prefix + "feedback");
  auto snapshot = [&]() {
    check(tv.isStartpointPin(qa) == clocked && tv.isStartpointPin(qb) == clocked, "latch launch boundaries");
    std::vector<float> values;
    for (auto mode : {late, early}) {
      for (auto rf : {rise, RiseFall::kFall}) {
        for (auto pin : {da, db, sink}) {
          const float arrival = tv.pinArrival(pin, mode, rf), slew = tv.pinSlew(pin, mode, rf);
          check(std::isfinite(arrival) && arrival > 0 && std::isfinite(slew) && slew > 0, prefix + "feedback timing");
          values.push_back(arrival);
          values.push_back(slew);
          const float slack = tv.pinSlack(pin, mode, rf);
          if (!clocked && pin == da) {
            check(!std::isfinite(slack), "cut A/D -> A/Q must stop reverse propagation");
          } else {
            check(std::isfinite(slack), prefix + "finite feedback and downstream slack");
            values.push_back(slack);
          }
        }
      }
    }
    if (!clocked) {
      // AUX seeds the loop. CTRL arrives much later and must never win at Q.
      const float ctrl = tv.pinArrival(dv.findInstPin(a, "CTRL"), late, rise);
      check(std::isfinite(ctrl) && tv.pinArrival(qa, late, rise) < tv.pinArrival(qb, late, rise) &&
                tv.pinArrival(qb, late, rise) < ctrl, "only AUX -> A/Q -> B/D -> B/Q propagates");
    }
    return values;
  };
  snapshot();
  const float before = tv.pinSlew(db, late, rise);
  ieco::NetRcTree load;
  load.net = na;
  load.node_pins = {qa, db};
  load.node_cap_f = {0.0, 40e-15};
  load.segments = {{0, 1, 0.0, 0.0}};
  tv.setNetRcTree(load);
  tv.updateIncremental();
  const auto incremental = snapshot();
  check(tv.pinSlew(db, late, rise) > before + 1e-12f, "feedback load must change B/D slew");
  tv.syncFromAuthoritativeSta();
  const auto full = snapshot();
  for (size_t i = 0; i < full.size(); ++i)
    check(std::abs(full[i] - incremental[i]) < 1e-13f, prefix + "incremental and full timing must agree");
  tv.detach();
  dv.rollbackTransaction(tx);
}

void checkDownstreamLatch(ieco::DesignView& dv, ieco::TimingView& tv) {
  const auto tx = dv.beginTransaction();
  const auto master = dv.findMaster("TRANSPARENT_LATCH");
  const auto a = dv.createInst("A", master, {7000, 0});
  const auto b = dv.createInst("B", master, {9000, 0});
  const auto c = dv.createInst("C", master, {11000, 0});
  const auto da = dv.findInstPin(a, "D"), qa = dv.findInstPin(a, "Q");
  const auto db = dv.findInstPin(b, "D"), qb = dv.findInstPin(b, "Q");
  const auto dc = dv.findInstPin(c, "D"), qc = dv.findInstPin(c, "Q");
  const auto sink = dv.findInstPin(dv.findInst("u_ff_a"), "D");
  const auto na = dv.createNet("qa_downstream"), nb = dv.createNet("qb_loop"), nc = dv.createNet("qc_loop");
  // A sorts before both loop members. Only B/AUX seeds the feedback path.
  check(dv.connectPin(dv.findInstPin(b, "AUX"), dv.findNet("din")) &&
            dv.connectPin(qb, nb) && dv.connectPin(dc, nb) &&
            dv.connectPin(qc, nc) && dv.connectPin(db, nc) && dv.connectPin(da, nc) &&
            dv.connectPin(qa, na) && dv.connectPin(sink, na), "wire B/C loop feeding A and FF/D");
  check(tv.attachFromCurrentIsta(), "attach downstream latch");
  auto verify = [&]() {
    for (auto mode : {late, early}) {
      for (auto rf : {rise, RiseFall::kFall}) {
        check(std::isfinite(tv.pinSlack(da, mode, rf)) && tv.pinArrival(qa, mode, rf) > tv.pinArrival(da, mode, rf),
              "A/D -> A/Q must remain intact in both directions");
        const auto slew = tv.pinSlew(sink, mode, rf);
        check(tv.isEndpointPin(sink) && std::isfinite(tv.pinArrival(sink, mode, rf)) &&
                  std::isfinite(slew) && slew > 0 && std::isfinite(tv.pinSlack(sink, mode, rf)),
              "FF/D must retain downstream timing");
      }
    }
    return tv.pinArrival(sink, late, rise);
  };
  const float before = verify();
  tv.setNetRcTree({nb, {qb, dc}, {0.0, 40e-15}, {{0, 1, 0.0, 0.0}}});
  tv.updateIncremental();
  const float incremental = verify();
  check(incremental > before + 1e-12f, "B/Q load change must reach FF/D through A");
  tv.syncFromAuthoritativeSta();
  check(std::abs(verify() - incremental) < 1e-13f, "full and incremental downstream arrival must agree");
  tv.detach();
  dv.rollbackTransaction(tx);
}

void checkTransparentLatchRequired(ieco::DesignView& dv, ieco::TimingView& tv) {
  const auto tx = dv.beginTransaction();
  const auto launch = dv.createInst("FF_LAUNCH", dv.findMaster("FF_LAUNCH"), {7000, 0});
  const auto up = dv.createInst("BUF_UP", dv.findMaster("LINK_BUF"), {9000, 0});
  const auto latch = dv.createInst("LAT_BOTH", dv.findMaster("LAT_BOTH"), {11000, 0});
  const auto slow = dv.createInst("BUF_SLOW", dv.findMaster("LINK_BUF"), {13000, 0});
  const auto down = dv.createInst("FF_DOWN", dv.findMaster("DFF_MIN_B"), {15000, 0});
  const auto y = dv.findInstPin(up, "Y"), d = dv.findInstPin(latch, "D"), q = dv.findInstPin(latch, "Q");
  const auto out = dv.findInstPin(slow, "Y"), sink = dv.findInstPin(down, "D");
  const auto n1 = dv.createNet("launch_q"), n2 = dv.createNet("up_y");
  const auto n3 = dv.createNet("latch_q"), n4 = dv.createNet("slow_y");
  for (auto inst : {launch, latch, down})
    check(dv.connectPin(dv.findInstPin(inst, "CK"), dv.findNet("clk")), "wire checked latch path clock");
  check(dv.connectPin(dv.findInstPin(launch, "Q"), n1) && dv.connectPin(dv.findInstPin(up, "A"), n1) &&
            dv.connectPin(y, n2) && dv.connectPin(d, n2) && dv.connectPin(q, n3) &&
            dv.connectPin(dv.findInstPin(slow, "A"), n3) && dv.connectPin(out, n4), "wire checked latch path");
  check(tv.attachFromCurrentIsta() && tv.isStartpointPin(dv.findInstPin(launch, "Q")) &&
            tv.isEndpointPin(d) && !tv.isStartpointPin(q), "checked D and transparent Q boundaries");
  const float local = tv.pinRequired(d, late, rise);
  const float hold = tv.pinRequired(d, early, rise);
  check(std::isfinite(local) && std::isfinite(hold), "latch D must have local setup and hold checks");
  tv.detach();

  check(dv.connectPin(sink, n4) && tv.attachFromCurrentIsta() && tv.isEndpointPin(sink), "attach downstream FF");
  // Start with a setup violation at FF_DOWN/D, then increase the wire delay incrementally.
  ieco::NetRcTree wire{n4, {out, sink}, {0.0, 40e-15}, {{0, 1, 40000.0, 0.0}}};
  tv.setNetRcTreeForCorner(late, wire);
  tv.syncFromAuthoritativeSta();
  const std::vector<ieco::PinId> latch_path{dv.findInstPin(launch, "Q"), dv.findInstPin(up, "A"), y, d};
  auto verify = [&]() {
    const auto ends = tv.findPathEnds(late, 16);
    check(!ends.empty() && ends.front().endpoint_pin == sink, "FF_DOWN/D must be the worst setup path end");
    const auto& worst = ends.front();
    const float required = tv.pinRequired(sink, late, worst.rf);
    check(worst.slack_s < 0 && std::abs(worst.required_s - required) < 1e-13f &&
              std::abs(worst.slack_s - (required - tv.pinArrival(sink, late, worst.rf))) < 1e-13f,
          "FF_DOWN/D must report its own required time and negative slack");
    const auto latch_end = std::find_if(ends.begin(), ends.end(), [&](const auto& end) {
      return end.endpoint_pin == d && end.rf == rise;
    });
    check(latch_end != ends.end() && latch_end->path_pins == latch_path, "reconstruct the path to LAT_BOTH/D");
    check(latch_end->slack_s > 0 && std::abs(latch_end->required_s - local) < 1e-13f &&
              std::abs(latch_end->slack_s - (local - tv.pinArrival(d, late, rise))) < 1e-13f,
          "LAT_BOTH/D must report its own passing setup check");
    const float latch_slack = tv.endpointWorstSlack(d, late);
    check(latch_slack > 0 && std::abs(latch_slack - latch_end->slack_s) < 1e-13f &&
              tv.pinWorstSlack(d, late) < 0,
          "LAT_BOTH/D must pass locally despite the propagated FF_DOWN/D violation");
    check(tv.endpointWorstSlack(sink, late) == tv.pinWorstSlack(sink, late),
          "FF_DOWN/D endpoint and pin slack must agree");

    const float sink_slack = tv.pinRequired(sink, late, rise) - tv.pinArrival(sink, late, rise);
    const float rd = tv.pinRequired(d, late, rise), ry = tv.pinRequired(y, late, rise);
    // The single positive-unate path must have the same setup slack back through D and Y.
    for (auto pin : {d, y})
      check(std::abs(tv.pinRequired(pin, late, rise) - tv.pinArrival(pin, late, rise) - sink_slack) < 1e-13f,
            "FF_DOWN setup requirement must propagate through LAT_BOTH/D to BUF_UP/Y");
    check(rd < local - 1e-12f && ry < local - 1e-12f, "downstream setup must beat the local latch check");
    check(std::abs(tv.pinRequired(d, early, rise) - hold) < 1e-13f, "tighter local latch hold must survive");
    return std::pair{rd, ry};
  };
  const auto before = verify();
  wire.segments.front().resistance_ohm = 50000.0;
  tv.setNetRcTreeForCorner(late, wire);
  tv.updateIncremental();
  const auto incremental = verify();
  check(incremental.first < before.first - 1e-12f && incremental.second < before.second - 1e-12f,
        "downstream wire delay must tighten both required times incrementally");
  const float violation = tv.pinWorstSlack(sink, late);
  check(violation < 0 && std::abs(tv.globalMetrics().setup_tns - violation) < 1e-13f,
        "downstream setup violation must count only once in TNS");
  tv.syncFromAuthoritativeSta();
  const auto full = verify();
  check(std::abs(full.first - incremental.first) < 1e-13f && std::abs(full.second - incremental.second) < 1e-13f,
        "incremental latch and upstream required times must match a full rebuild");

  struct LatchTiming {
    CornerMode mode;
    float pin_slack, endpoint_slack, rise_required, fall_required;
  };
  auto snapshot = [&](CornerMode mode) {
    return LatchTiming{mode, tv.pinWorstSlack(d, mode), tv.endpointWorstSlack(d, mode),
                       tv.pinRequired(d, mode, rise), tv.pinRequired(d, mode, RiseFall::kFall)};
  };
  const LatchTiming baseline[] = {snapshot(late), snapshot(early)};
  auto checkNoOp = [&](const std::string& stage) {
    for (const auto& expected : baseline) {
      const auto actual = snapshot(expected.mode);
      const auto label = stage + (expected.mode == late ? " LAT_BOTH/D setup" : " LAT_BOTH/D hold");
      check(std::abs(actual.pin_slack - expected.pin_slack) < 1e-13f, label + " propagated slack changed");
      check(std::abs(actual.endpoint_slack - expected.endpoint_slack) < 1e-13f, label + " endpoint slack changed");
      check(std::abs(actual.rise_required - expected.rise_required) < 1e-13f, label + " rise required time changed");
      check(std::abs(actual.fall_required - expected.fall_required) < 1e-13f, label + " fall required time changed");
    }
  };
  {
    ieco::TimingView::TrialScope trial(tv, std::span<const ieco::InstId>(&up, 1));
    for (auto accuracy : {TrialAccuracy::kLocalProjection, TrialAccuracy::kFullIncremental}) {
      const auto result = trial.evaluateTrialDetailed(accuracy);
      check(result.valid && result.actual_accuracy == accuracy, "no-op latch trial must use the requested accuracy");
      checkNoOp(accuracy == TrialAccuracy::kLocalProjection ? "local projection" : "full incremental");
    }
  }
  checkNoOp("rollback");
  tv.detach();
  dv.rollbackTransaction(tx);
}

void checkMinOnlyHold(ieco::DesignView& dv, ieco::TimingView& tv) {
  auto max_db = STADM.getDatabase();
  auto& cells = max_db.liberty().get_cell_map();
  auto& a_checks = cells.at("DFF_MIN_A").get_check_arc_list();
  std::erase_if(a_checks, [](const auto& chk) { return chk.get_check_type() != ista::TimingCheckType::kHold; });
  check(!a_checks.empty(), "fixture requires a hold check");
  cells.at("DFF_MIN_B").get_check_arc_list() = a_checks;
  auto min_db = max_db;
  cells.at("DFF_MIN_B").get_check_arc_list().clear();
  const auto tx = dv.beginTransaction();
  check(tv.attachFromIsta(&max_db, nullptr, &min_db, nullptr) && tv.hasDualCorner(), "attach min-only hold fixture");
  ieco::test::checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", true);
  const auto a = dv.findInst("u_ff_a");
  const auto da = dv.findInstPin(a, "D"), db = dv.findInstPin(dv.findInst("u_ff_b"), "D");
  auto hold = [&](ieco::PinId pin) {
    const float slack = tv.pinSlack(pin, early, rise);
    check(tv.isEndpointPin(pin) && std::isfinite(slack), "min-only hold must create a capture boundary");
    return slack;
  };
  const float reference = hold(db);
  check(std::abs(hold(da) - reference) < 1e-13f, "identical effective hold checks must agree");
  check(dv.replaceMaster(a, dv.findMaster("DFF_MIN_B")), "resize to min-only hold FF");
  tv.updateIncremental();
  const float incremental = hold(da);
  tv.syncFromAuthoritativeSta();
  check(std::abs(incremental - reference) < 1e-13f && std::abs(hold(da) - incremental) < 1e-13f,
        "min-only hold must survive resize and full rebuild");
  tv.detach();
  dv.rollbackTransaction(tx);
}

void checkLaunchEquivalence(ieco::DesignView& dv, ieco::TimingView& tv) {
  auto db = STADM.getDatabase();
  auto& cells = db.liberty().get_cell_map();
  auto& a = cells.at("DFF_MIN_A");
  auto& c = cells.at("DFF_RF_BOTH");
  c.get_check_arc_list() = a.get_check_arc_list();
  // Reuse the fixture's rising CK -> Q tables. B retains no launch arc.
  for (const auto& arc : cells.at("CLOCKED_LATCH").get_cell_arc_list()) {
    if (arc.get_is_clock_arc()) a.get_cell_arc_list().push_back(arc);
  }
  check(a.get_cell_arc_list().size() == 1 && !a.get_cell_arc_list().front().get_timing_arc_list().empty(),
        "fixture requires one rising launch arc");
  c.get_cell_arc_list() = a.get_cell_arc_list();
  for (auto& variant : c.get_cell_arc_list().front().get_timing_arc_list())
    variant.set_trigger_trans_type(ista::TransType::kFall);
  check(tv.attachFromIsta(&db, nullptr), "attach launch coverage fixture");
  for (const std::string name : {"DFF_MIN_A", "DFF_MIN_B", "DFF_RF_BOTH"}) {
    const auto mid = dv.findMaster(name);
    check(tv.isMasterSequential(mid) && tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid},
          name + " must be isolated by CK -> Q coverage");
  }
  tv.detach();
}

void checkPartialMinModels(const fs::path& work_dir, const fs::path& max, ieco::DesignView& dv, ieco::TimingView& tv) {
  using namespace ieco::test;
  const auto partial = work_dir / "partial_delays.lib", hold = work_dir / "hold_only.lib";
  writeText(partial, checkCoverageLib("partial_delays", false, CheckCoverage::kMissingHold, 20, feedbackLib(true), R"LIB(
      timing () { related_pin : "A"; timing_type : combinational; timing_sense : positive_unate;
        cell_rise (scalar) { values ("90"); }
      }
)LIB"));
  // No usable min delays. A gets a new hold constraint and B has only setup.
  auto checks = checkCoverageLib("hold_only", false, CheckCoverage::kMissingHold, 20, R"LIB(
    cell (FF_LAUNCH) {
      ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
      pin (CK) { direction : input; clock : true; }
      pin (AUX) { direction : input; }
      pin (CTRL) { direction : input; }
      pin (D) { direction : input;
        timing () { related_pin : "CK"; timing_type : setup_rising; }
        timing () { related_pin : "CK"; timing_type : hold_rising; }
      }
      pin (Q) { direction : output; function : "IQ";
        timing () { related_pin : "CK"; timing_type : rising_edge; }
        timing () { related_pin : "D"; timing_type : combinational; }
      }
    }
)LIB", R"LIB(      timing () { related_pin : "A"; timing_type : combinational;
        rise_transition (scalar) { values ("10"); }
      }
)LIB");
  const auto old_hold = checkConstraints("hold_rising");
  checks.replace(checks.find(old_hold), old_hold.size(), R"LIB(
      timing () { related_pin : "CK"; timing_type : hold_rising;
        rise_constraint (scalar) { values ("80"); }
        fall_constraint (scalar) { values ("80"); }
      }
)LIB");
  writeText(hold, checks);

  // Leave the latch clock unconstrained so only D can supply a finite Q arrival.
  const auto tx = dv.beginTransaction();
  const auto mid = dv.findMaster("CLOCKED_LATCH");
  const auto latch = dv.createInst("u_partial", mid, {7000, 0});
  const auto q = dv.findInstPin(latch, "Q"), y = dv.findInstPin(dv.findInst("u_buf"), "Y");
  check(dv.connectPin(dv.findInstPin(latch, "D"), dv.findNet("din")) &&
            dv.connectPin(q, dv.createNet("partial_q")), "wire transparent latch");
  const auto a = dv.findInstPin(dv.findInst("u_ff_a"), "D"), b = dv.findInstPin(dv.findInst("u_ff_b"), "D");
  STAI.runSTA();
  check(tv.attachFromCurrentIsta() && !tv.isStartpointPin(q), "attach transparent latch without a launch seed");
  const float inherited_hold = tv.pinSlack(b, early, rise);
  check(std::isfinite(inherited_hold), "max FF must supply hold slack");
  auto verify = [&](const fs::path& min) {
    check(tv.hasDualCorner() && tv.isEndpointPin(b), "setup-only min FF preserves the hold endpoint");
    nearNs(tv.pinSlack(b, early, rise), inherited_hold * 1e9, "B inherits its max hold check");
    for (auto rf : {rise, RiseFall::kFall}) {
      nearNs(tv.pinArrival(y, early, rf), tv.pinArrival(y, late, rf) * 1e9, "rise-only min A -> Y inherits both delays");
      nearNs(tv.pinArrival(q, early, rf), tv.pinArrival(q, late, rf) * 1e9, "latch inherits D -> Q alongside min CK -> Q");
    }
    if (min == partial) {
      const auto clock = tv.predictCellArc(mid, "CK", "Q", 1e-15f, 20e-12f, early);
      check(clock.valid && !tv.isStartpointPin(q), "latch has a clock arc but no clock launch");
      nearNs(clock.delay_s, 0.070, "min latch clock delay");
    } else {
      check(tv.isEndpointPin(a), "hold-only min corner survives delay filtering");
      nearNs(tv.pinSlack(a, early, rise), -0.030, "50 ps arrival minus 80 ps min hold");
    }
    tv.detach();
  };
  check(tv.loadMinCornerLiberty({partial.string()}), "load separate partial min delays");
  verify(partial);
  for (const auto& min : {partial, hold}) {
    STAI.destroySTA();
    check(dmInst->readLib({max.string(), min.string()}) &&
              STAI.initSTA({{"-temp_directory_path", (work_dir / "checks_sta").string()},
                            {"-min_lib_paths", std::vector<std::string>{min.string()}}}), "initialize native partial min models");
    STAI.runSTA();
    check(tv.attachFromCurrentIsta(), "attach native partial min models");
    verify(min);
  }
  dv.rollbackTransaction(tx);
}

std::string conditionalLib(bool is_min) {
  using namespace ieco::test;
  std::string lib = kClassificationLib;
  lib.resize(lib.find("  bus_naming_style"));
  lib.replace(lib.find("classification_lib"), std::string_view("classification_lib").size(),
              is_min ? "conditional_min" : "conditional_max");
  lib += R"LIB(  cell(LINK_BUF) {
    pin(A){direction:input;}
    pin(Y){direction:output; function:"A";
      timing(){related_pin:"A"; timing_type:combinational; timing_sense:positive_unate;
        cell_rise(scalar){values("35");} rise_transition(scalar){values("15");}}}
  }
)LIB";
  for (const std::string name : {"CLK_BUF", "CLK_INV", "CLK_AMBIG", "TIE_HIGH", "TIE_LOW", "TRI_LOW", "TRI_HIGH"}) {
    const bool inv = name == "CLK_INV";
    lib += "  cell(" + name + ") { pin(A){direction:input;} pin(Y){direction:output; ";
    if (name.starts_with("TRI_")) {
      lib += name == "TRI_LOW" ? R"(function:"0"; three_state:"A";)" : R"(function:"1"; three_state:"A";)";
    } else if (name.starts_with("TIE_")) {
      lib += name == "TIE_HIGH" ? "function:\"1\";" : "function:\"0\";";
    } else {
      lib += inv ? "function:\"!A\";" : "function:\"A\";";
      lib += R"(timing(){related_pin:"A"; timing_type:combinational; timing_sense:)";
      lib += name == "CLK_AMBIG" ? "non_unate;" : inv ? "negative_unate;" : "positive_unate;";
      lib += R"(cell_rise(scalar){values("30");} cell_fall(scalar){values("40");}
        rise_transition(scalar){values("15");} fall_transition(scalar){values("18");}})";
    }
    lib += "}}\n";
  }
  for (const std::string name : {"DFF_MIN_A", "DFF_MIN_B", "DFF_RF_BOTH", "DFF_R_ONLY", "DFF_R_ONLY_X2", "DFF_WHEN"}) {
    const bool conditional = name == "DFF_MIN_A";
    const bool falling = name.starts_with("DFF_R_ONLY");
    const std::string edge = falling ? "falling" : "rising";
    lib += "  cell(" + name + ") {\n";
    lib += falling ? R"(ff(IQ,IQN){clocked_on:"!CK"; next_state:"D";})"
                   : R"(ff(IQ,IQN){clocked_on:"CK"; next_state:"D";})";
    lib += name == "DFF_WHEN" ? "pin(CK){direction:input; clock:true; capacitance:0.040;}"
                              : "pin(CK){direction:input; clock:true; capacitance:0.004;}";
    lib += R"LIB(
      pin(SE){direction:input;}
      pin(D){direction:input;
)LIB";
    lib += checkConstraints("setup_" + edge, true);
    if (name == "DFF_MIN_B") {
      lib += is_min ? R"(timing(){related_pin:"CK"; timing_type:hold_rising; when:"SE";
                            rise_constraint(scalar){values("10");}})"
                    : R"(timing(){related_pin:"CK"; timing_type:hold_rising;
                            rise_constraint(scalar){values("65");}})";
    } else if (!conditional) {
      lib += checkConstraints("hold_" + edge, true);
    } else if (is_min) {
      lib += R"(timing(){related_pin:"CK"; timing_type:hold_rising; when:"SE";
        rise_constraint(scalar){values("70");}})";
    } else {
      lib += R"LIB(timing(){related_pin:"CK"; timing_type:hold_rising; when:"SE";
        rise_constraint(scalar){values("90");} fall_constraint(scalar){values("60");}}
      timing(){related_pin:"CK"; timing_type:hold_rising; when:"!SE";
        rise_constraint(scalar){values("30");} fall_constraint(scalar){values("40");}})LIB";
    }
    lib += R"(} pin(Q){direction:output; function:"IQ";)";
    if (is_min && name == "DFF_MIN_B") {
      lib += R"(timing(){related_pin:"D"; timing_type:combinational; cell_rise(scalar){values("99");}})";
    } else if (conditional) {
      lib += R"(timing(){related_pin:"CK"; timing_type:rising_edge; when:"SE";
        cell_rise(scalar){values("20");} cell_fall(scalar){values("25");}})";
      if (!is_min)
        lib += R"(timing(){related_pin:"CK"; timing_type:rising_edge; when:"!SE";
          cell_rise(scalar){values("50");} cell_fall(scalar){values("55");}})";
    } else {
      lib += R"(timing(){related_pin:"CK"; timing_type:)" + edge + R"(_edge;
        cell_rise(scalar){values("20");} cell_fall(scalar){values("45");}})";
    }
    lib += "}}\n";
  }
  return lib + "}\n";
}

void checkEditedBoundaries(ieco::DesignView& dv, ieco::TimingView& tv) {
  const auto rising = dv.findMaster("DFF_RF_BOTH"), falling = dv.findMaster("DFF_R_ONLY");
  const auto ff = dv.createInst("new_ff", rising, {8000, 0});
  const auto ck = dv.findInstPin(ff, "CK"), d = dv.findInstPin(ff, "D"), q = dv.findInstPin(ff, "Q");
  check(dv.connectPin(ck, dv.findNet("clk")) && dv.connectPin(d, dv.findNet("din")) &&
            dv.connectPin(q, dv.createNet("new_q")), "wire post-attach FF");
  auto snapshot = [&] {
    check(tv.isStartpointPin(q) && tv.isEndpointPin(d) && tv.isClockPin(ck), "post-attach FF boundaries");
    std::vector<float> result;
    for (auto m : {late, early}) {
      for (auto rf : {rise, RiseFall::kFall}) {
        const auto arrival = tv.pinArrival(q, m, rf), slack = tv.pinSlack(d, m, rf);
        check(std::isfinite(arrival) && std::isfinite(slack), "edited FF requires finite launch and capture");
        result.push_back(arrival);
        result.push_back(slack);
      }
    }
    return result;
  };
  auto verify = [&] {
    tv.updateIncremental();
    auto incremental = snapshot();
    tv.syncFromAuthoritativeSta();
    check(incremental == snapshot(), "edited FF incremental timing differs from authoritative sync");
    return incremental;
  };
  const auto before = verify();
  nearNs(before.front(), .020, "created rising FF");
  check(dv.replaceMaster(ff, falling), "replace with falling FF");
  const auto after = verify();
  nearNs(after.front(), .520, "replaced falling FF");
  check(before[1] != after[1], "capture did not change edge");
  {
    ieco::TimingView::TrialScope trial(tv, std::span<const ieco::InstId>(&ff, 1));
    ieco::EcoTransaction tx(dv);
    check(dv.replaceMaster(ff, rising), "trial rising FF");
    check(trial.evaluateTrialDetailed().valid && snapshot() == before, "trial did not refresh FF edges");
    tx.rollback();
  }
  check(snapshot() == after && verify() == after, "rollback did not restore falling FF boundaries");
  {
    ieco::TimingView::TrialScope trial(tv, std::span<const ieco::InstId>(&ff, 1));
    ieco::EcoTransaction tx(dv);
    check(dv.disconnectPin(ck), "disconnect post-attach clock");
    trial.evaluateTrialDetailed();
    check(!tv.isStartpointPin(q) && !tv.isEndpointPin(d) && !std::isfinite(tv.pinArrival(q, late, rise)),
          "disconnected clock left sequential boundaries active");
    tx.rollback();
  }
  check(snapshot() == after && verify() == after, "clock rewire rollback lost FF timing");
  check(dv.destroyInst(ff), "remove post-attach FF");
  tv.updateIncremental();
  check(!tv.isStartpointPin(q) && !tv.isEndpointPin(d) && !tv.isClockPin(ck), "destroyed FF retained boundary flags");
}

void checkRiseOnlyClock(ieco::DesignView& dv, ieco::TimingView& tv) {
  const auto buf = dv.findInst("u_buf"), a = dv.findInstPin(buf, "A"), y = dv.findInstPin(buf, "Y");
  check(dv.disconnectPin(a) && dv.connectPin(a, dv.findNet("clk")), "connect rise-only clock buffer");
  const auto rising = dv.findInst("u_ff_a"), falling = dv.findInst("u_ff_b");
  check(dv.replaceMaster(rising, dv.findMaster("DFF_RF_BOTH")) &&
            dv.replaceMaster(falling, dv.findMaster("DFF_R_ONLY")), "set opposite FF polarities");
  for (auto ff : {rising, falling}) {
    const auto ck = dv.findInstPin(ff, "CK");
    check(dv.disconnectPin(ck) && dv.connectPin(ck, dv.pinNet(y)), "rewire FF to buffered clock");
  }
  tv.setPropagatedClock(true);
  tv.updateIncremental();
  for (auto m : {early, late}) {
    nearNs(tv.pinArrival(y, m, rise), .035, "rise-only clock delay");
    check(!std::isfinite(tv.pinArrival(y, m, RiseFall::kFall)) && tv.pinSlew(y, m, RiseFall::kFall) == 0,
          "rise-only buffer fabricated a falling clock");
    for (auto rf : {rise, RiseFall::kFall}) {
      check(std::isfinite(tv.pinArrival(dv.findInstPin(rising, "Q"), m, rf)) &&
                std::isfinite(tv.pinSlack(dv.findInstPin(rising, "D"), m, rf)), "valid rising FF lost timing");
      check(!std::isfinite(tv.pinArrival(dv.findInstPin(falling, "Q"), m, rf)) &&
                !std::isfinite(tv.pinSlack(dv.findInstPin(falling, "D"), m, rf)), "missing clock edge launched or captured");
    }
  }
}

ieco::NetId addGate(ieco::DesignView& dv, const std::string& name, const std::string& master, ieco::NetId input) {
  const auto gate = dv.createInst(name, dv.findMaster(master), {9000, 0});
  const auto output = dv.createNet(name + "_y");
  check(dv.connectPin(dv.findInstPin(gate, "Y"), output), "connect " + name + " output");
  if (input != ieco::kInvalidId) check(dv.connectPin(dv.findInstPin(gate, "A"), input), "connect " + name + " input");
  return output;
}

ieco::InstId addRegister(ieco::DesignView& dv, const std::string& name, const std::string& master, ieco::NetId clock) {
  const auto ff = dv.createInst(name, dv.findMaster(master), {10000, 0});
  check(dv.connectPin(dv.findInstPin(ff, "CK"), clock) &&
            dv.connectPin(dv.findInstPin(ff, "D"), dv.findNet("din")) &&
            dv.connectPin(dv.findInstPin(ff, "Q"), dv.createNet(name + "_q")), "wire " + name);
  return ff;
}

void checkLiveCases(ieco::EcoSession& session) {
  auto& dv = session.design();
  auto& tv = session.timing();
  const auto ff = dv.findInst("u_ff_a"), se = dv.findInstPin(ff, "SE");
  const auto zero = dv.findNet("se0"), one = dv.findNet("se1");
  auto verify = [&](ieco::InstId inst, bool value) {
    const auto d = dv.findInstPin(inst, "D"), q = dv.findInstPin(inst, "Q");
    nearNs(tv.pinSlack(d, early, rise), value ? -.020 : .020, "live rising hold");
    nearNs(tv.pinSlack(d, early, RiseFall::kFall), value ? -.010 : .010, "live falling hold");
    for (auto mode : {early, late}) {
      nearNs(tv.pinArrival(q, mode, rise), value ? .020 : .050, "live rising delay");
      nearNs(tv.pinArrival(q, mode, RiseFall::kFall), value ? .025 : .055, "live falling delay");
    }
  };
  auto rewire = [&](ieco::PinId pin, ieco::NetId net) {
    check(dv.disconnectPin(pin) && dv.connectPin(pin, net), "rewire conditional SE");
  };
  rewire(se, zero);
  tv.updateIncremental();
  verify(ff, false);
  {
    ieco::ScopedCallbackPause pause(session.eventBus());
    ieco::TimingView::TrialScope trial(tv, {});
    ieco::EcoTransaction tx(dv);
    rewire(se, one);
    check(trial.evaluateTrialDetailed().valid, "unseeded live case trial");
    verify(ff, true);
    tx.rollback();
  }
  verify(ff, false);
  const auto fresh = addRegister(dv, "new_conditional", "DFF_MIN_A", dv.findNet("clk"));
  const auto fresh_se = dv.findInstPin(fresh, "SE");
  check(dv.connectPin(fresh_se, zero), "connect new SE");
  rewire(se, one);
  auto compare = [&](bool a, bool b) {
    tv.updateIncremental();
    verify(ff, a);
    verify(fresh, b);
    tv.syncFromAuthoritativeSta();
    verify(ff, a);
    verify(fresh, b);
  };
  compare(true, false);
  rewire(fresh_se, one);
  const auto inv = addGate(dv, "case_inv", "CLK_INV", one);
  rewire(se, addGate(dv, "case_buf", "CLK_BUF", inv));
  compare(false, true);
  rewire(dv.findInstPin(dv.findInst("case_inv"), "A"), zero);
  compare(true, true);
  rewire(se, addGate(dv, "tie", "TIE_LOW", ieco::kInvalidId));
  compare(false, true);
  check(dv.replaceMaster(dv.findInst("tie"), dv.findMaster("TIE_HIGH")), "replace tie");
  compare(true, true);

  auto unknown = [&] {
    const auto q = dv.findInstPin(ff, "Q");
    nearNs(tv.pinArrival(q, late, rise), .050, "unknown bus retains slow variant");
    nearNs(tv.pinArrival(q, early, rise), .020, "unknown bus retains fast variant");
    nearNs(tv.pinSlack(dv.findInstPin(ff, "D"), early, rise), -.020, "unknown bus retains worst hold");
  };
  const auto bus = addGate(dv, "bus_low", "TIE_LOW", ieco::kInvalidId);
  rewire(se, bus);
  tv.updateIncremental();
  verify(ff, false);
  for (const std::string master : {"TIE_LOW", "TIE_HIGH", "CLK_BUF"}) {
    ieco::TimingView::TrialScope trial(tv, {});
    ieco::EcoTransaction tx(dv);
    const auto other = dv.createInst("driver_" + master, dv.findMaster(master), {9000, 0});
    check(dv.connectPin(dv.findInstPin(other, "Y"), bus), "add competing driver");
    check(trial.evaluateTrialDetailed().valid, "shared bus trial");
    if (master == "TIE_LOW") verify(ff, false);
    else unknown();
    tx.rollback();
  }
  tv.updateIncremental();
  verify(ff, false);

  const auto tri = addGate(dv, "tri_low", "TRI_LOW", zero);
  const auto hi = dv.createInst("tri_high", dv.findMaster("TRI_HIGH"), {9000, 0});
  const auto disable_low = dv.findInstPin(dv.findInst("tri_low"), "A"), disable_high = dv.findInstPin(hi, "A");
  check(dv.connectPin(disable_high, one) && dv.connectPin(dv.findInstPin(hi, "Y"), tri), "wire shared tri-state bus");
  rewire(se, tri);
  tv.updateIncremental();
  verify(ff, false);
  for (const auto [low, high] : {std::pair{one, zero}, {zero, zero}, {dv.findNet("din"), zero}, {one, one}}) {
    {
      ieco::ScopedCallbackPause pause(session.eventBus());
      ieco::TimingView::TrialScope trial(tv, {});
      ieco::EcoTransaction tx(dv);
      if (low != zero) rewire(disable_low, low);
      if (high != one) rewire(disable_high, high);
      check(trial.evaluateTrialDetailed().valid, "tri-state enable trial");
      if (low == one && high == zero) verify(ff, true);
      else unknown();
      tx.rollback();
    }
    verify(ff, false);
  }
}

void checkLiveClocks(ieco::EcoSession& session) {
  auto& dv = session.design();
  auto& tv = session.timing();
  const auto clk2 = dv.findNet("clk2");
  const auto trunk = addGate(dv, "trunk", "CLK_BUF", clk2);
  const auto buffered = addGate(dv, "branch_buf", "CLK_BUF", trunk);
  const auto positive = addRegister(dv, "positive", "DFF_RF_BOTH", buffered);
  const auto inv_a = addGate(dv, "branch_a", "CLK_INV", trunk);
  const auto inv_b = addGate(dv, "branch_b", "CLK_INV", trunk);
  const auto a = addRegister(dv, "inverted_a", "DFF_RF_BOTH", inv_a);
  const auto b = addRegister(dv, "inverted_b", "DFF_RF_BOTH", inv_b);
  const auto ck = dv.findInstPin(positive, "CK"), q = dv.findInstPin(positive, "Q"), d = dv.findInstPin(positive, "D");
  const auto ca = dv.findInstPin(a, "CK"), cb = dv.findInstPin(b, "CK");
  // Domain queries require a constrained downstream path.
  for (const auto ff : {positive, a, dv.findInst("u_ff_a")}) {
    const auto capture = addRegister(dv, "capture_" + std::to_string(ff), "DFF_RF_BOTH", buffered);
    const auto data = dv.findInstPin(capture, "D");
    check(dv.disconnectPin(data) && dv.connectPin(data, dv.pinNet(dv.findInstPin(ff, "Q"))), "wire capture path");
  }
  auto snapshot = [&](ieco::InstId ff) {
    const auto data = dv.findInstPin(ff, "D"), output = dv.findInstPin(ff, "Q");
    check(tv.isStartpointPin(output) && tv.isEndpointPin(data), "live clock boundaries");
    std::vector<float> result;
    for (auto m : {late, early}) {
      for (auto rf : {rise, RiseFall::kFall}) {
        result.push_back(tv.pinArrival(output, m, rf));
        result.push_back(tv.pinRequired(data, m, rf));
      }
    }
    for (float t : result) check(std::isfinite(t), "live clock needs finite launch and capture");
    return result;
  };
  tv.updateIncremental();
  const auto pos = snapshot(positive), neg = snapshot(a);
  nearNs(pos.front(), .020, "new buffered clock launch");
  nearNs(neg.front(), .770, "new inverted clock uses source falling edge");
  check(snapshot(b) == neg, "two inverted branches must agree");
  const auto domain2 = tv.pinClockDomainId(q);
  const auto existing = dv.findInst("u_ff_a"), old_ck = dv.findInstPin(existing, "CK"), old_q = dv.findInstPin(existing, "Q");
  const auto domain1 = tv.pinClockDomainId(old_q);
  const auto orig = snapshot(existing);
  check(domain1 && domain2 && domain1 != domain2 && tv.pinClockDomainId(dv.findInstPin(a, "Q")) == domain2,
        "new FFs must inherit the second clock domain");
  tv.syncFromAuthoritativeSta();
  check(snapshot(positive) == pos && snapshot(a) == neg, "new clock timing differs after sync");
  {
    ieco::TimingView::TrialScope trial(tv, {});
    ieco::EcoTransaction tx(dv);
    check(dv.disconnectPin(old_ck) && dv.connectPin(old_ck, buffered), "cross-domain rewire");
    check(trial.evaluateTrialDetailed().valid && tv.pinClockDomainId(old_q) == domain2, "rewired FF retained old clock");
    const auto switched = snapshot(existing);
    tv.syncFromAuthoritativeSta();
    check(switched == snapshot(existing) && tv.pinClockDomainId(old_q) == domain2, "domain switch differs after sync");
    tx.rollback();
  }
  tv.updateIncremental();
  check(tv.pinClockDomainId(old_q) == domain1 && snapshot(existing) == orig, "rollback lost original clock domain");

  {
    ieco::TimingView::TrialScope trial(tv, {});
    ieco::EcoTransaction tx(dv);
    check(dv.disconnectPin(old_ck) && dv.connectPin(old_ck, dv.findNet("din")), "move CK onto non-clock net");
    check(trial.evaluateTrialDetailed().valid && !tv.isStartpointPin(old_q) &&
              !tv.isEndpointPin(dv.findInstPin(existing, "D")), "stale clock survived a data-net rewire");
    tx.rollback();
  }
  check(snapshot(existing) == orig, "data-net rollback lost clock boundaries");

  const auto small = dv.findMaster("DFF_RF_BOTH"), falling = dv.findMaster("DFF_R_ONLY");
  auto pausedSwap = [&](ieco::MasterId master) {
    ieco::ScopedCallbackPause pause(session.eventBus());
    check(dv.replaceMaster(positive, master), "paused register replacement");
  };
  pausedSwap(falling);
  tv.updateIncremental();
  const auto fall = snapshot(positive);
  nearNs(fall.front(), .770, "paused falling launch");
  check(pos[1] != fall[1], "paused capture edge did not change");
  tv.syncFromAuthoritativeSta();
  check(snapshot(positive) == fall, "paused timing differs from sync");
  pausedSwap(small);
  tv.updateIncremental();
  {
    ieco::ScopedCallbackPause pause(session.eventBus());
    ieco::TimingView::TrialScope trial(tv, {});
    ieco::EcoTransaction tx(dv);
    check(dv.replaceMaster(positive, falling), "unseeded replacement");
    check(trial.evaluateTrialDetailed(TrialAccuracy::kLocalProjection).valid && snapshot(positive) == fall,
          "unseeded paused trial missed the new edge");
    tx.rollback();
  }
  tv.updateIncremental();
  check(snapshot(positive) == pos, "unseeded rollback lost original edge");
  pausedSwap(falling);
  tv.updateIncremental();
  check(snapshot(positive) == fall, "rollback lost the next mutation");
  pausedSwap(small);

  tv.updateIncremental();
  {
    ieco::EcoTransaction tx(dv);
    const auto x2 = dv.findMaster("DFF_R_ONLY_X2");
    const auto equivalents = tv.equivMasters(falling);
    check(std::ranges::find(equivalents, x2) != equivalents.end(), "falling masters must be equivalent");
    pausedSwap(falling);
    check(dv.replaceMaster(positive, x2), "deliver equivalent falling replacement");
    tv.updateIncremental();
    const auto mixed = snapshot(positive);
    const auto slack = tv.pinSlack(d, late, rise);
    check(mixed == fall, "delivered replacement hid the paused edge change");
    tv.syncFromAuthoritativeSta();
    check(snapshot(positive) == mixed && tv.pinSlack(d, late, rise) == slack, "mixed replacement differs after sync");
    tx.rollback();
  }
  tv.updateIncremental();
  check(snapshot(positive) == pos, "mixed rollback lost rising master");

  const auto ambig = addGate(dv, "ambiguous", "CLK_AMBIG", trunk);
  const auto shared = addGate(dv, "after_ambiguous", "CLK_BUF", ambig);
  auto clockPair = [&](const std::string& prefix, ieco::NetId net) {
    auto make = [&](const std::string& suffix) {
      return dv.findInstPin(addRegister(dv, prefix + suffix, "DFF_RF_BOTH", net), "CK");
    };
    return std::pair{make("_a"), make("_b")};
  };
  const auto [ga, gb] = clockPair("direct", ambig);
  const auto [sa, sb] = clockPair("shared", shared);
  tv.setPropagatedClock(true);
  tv.updateIncremental();
  nearNs(tv.pinArrival(ga, late, rise), .070, "non-unate gate late input selection");
  nearNs(tv.pinArrival(ga, early, rise), .060, "non-unate gate early input selection");
  auto& derates = STADM.getDatabase().sdc().timingDerates();
  for (auto m : {early, late})
    check(tv.clockCpprCredit(ga, gb, m, rise) == 0, "identity derates credited opposite input edges");
  for (auto mode : {ista::AnalysisType::kMax, ista::AnalysisType::kMin})
    derates.set(mode, true, ista::TransType::kRise, ista::DerateDelay::kCell,
                mode == ista::AnalysisType::kMax ? 1.2 : .8, ista::DerateObject::kCell, "after_ambiguous");
  tv.setPropagatedClock(true);
  tv.updateIncremental();
  for (auto m : {early, late})
    nearNs(tv.clockCpprCredit(sa, sb, m, rise), .012, "only downstream shared OCV spread is common");
  tv.setPropagatedClock(false);
  tv.updateIncremental();
  for (const auto tr : {ista::TransType::kRise, ista::TransType::kFall}) {
    const double delta = tr == ista::TransType::kRise ? .1 : .3;
    derates.set(ista::AnalysisType::kMax, true, tr, ista::DerateDelay::kNet, 1 + delta);
    derates.set(ista::AnalysisType::kMin, true, tr, ista::DerateDelay::kNet, 1 - delta);
  }
  const auto common = dv.netDriverPin(trunk);
  tv.setNetRcTree({clk2, {dv.netDriverPin(clk2), dv.findInstPin(dv.findInst("trunk"), "A")},
                   {0, 20e-15}, {{0, 1, 1000, 0}}});
  tv.setNetRcTree({buffered, {dv.netDriverPin(buffered), ck}, {0, 10e-15}, {{0, 1, 1000, 0}}});
  tv.setPropagatedClock(true);
  tv.updateIncremental();
  for (auto m : {late, early}) {
    const auto common_fall = tv.clockCpprCredit(common, common, m, RiseFall::kFall);
    nearNs(common_fall, .012, "falling trunk spread");
    nearNs(tv.clockCpprCredit(common, common, m, rise), .004, "rising trunk spread");
    nearNs(tv.clockCpprCredit(ca, cb, m, rise), common_fall * 1e9, "inverted branches must share falling credit");
    check(tv.clockCpprCredit(ca, ck, m, rise) == 0, "opposite trunk polarities must suppress CPPR");
  }

  auto clockTiming = [&] {
    return std::vector<float>{tv.pinArrival(ck, late, rise), tv.pinArrival(q, late, rise),
                              tv.pinRequired(d, late, rise), tv.clockCpprCredit(ck, ck, late, rise)};
  };
  const auto before = clockTiming();
  const auto heavy = dv.findMaster("DFF_WHEN");
  std::vector<float> loaded;
  {
    tv.setPropagatedClock(false);
    tv.updateIncremental();
    dv.setClockNet(buffered, true);
    tv.updateIncremental();
    const auto old_cap = tv.netTotalCap(buffered, late);
    ieco::EcoTransaction tx(dv);
    check(dv.replaceMaster(positive, heavy), "ideal clock load change");
    tv.updateIncremental();
    check(tv.netTotalCap(buffered, late) > old_cap, "ideal cache retained old CK cap");
    tv.setPropagatedClock(true);
    tv.updateIncremental();
    const auto resized = clockTiming();
    for (size_t i = 0; i < before.size(); ++i)
      check(resized[i] > before[i], "ideal-to-propagated missed enlarged load");
    tv.syncFromAuthoritativeSta();
    check(clockTiming() == resized, "ideal-to-propagated differs from fresh propagation");
    tx.rollback();
    dv.setClockNet(buffered, false);
    tv.updateIncremental();
  }
  {
    ieco::TimingView::TrialScope trial(tv, {});
    ieco::EcoTransaction tx(dv);
    check(dv.replaceMaster(positive, heavy), "increase clock load");
    check(trial.evaluateTrialDetailed().valid, "clock load trial");
    loaded = clockTiming();
    for (size_t i = 0; i < before.size(); ++i)
      check(std::isfinite(loaded[i]) && loaded[i] > before[i], "clock load left timing value unchanged " + std::to_string(i));
    tx.rollback();
  }
  tv.updateIncremental();
  check(clockTiming() == before, "clock rollback lost arrivals or CPPR");
  {
    ieco::TimingView::TrialScope trial(tv, {});
    pausedSwap(heavy);
    check(trial.evaluateTrialDetailed().valid && clockTiming() == loaded, "paused clock load trial");
  }
  tv.updateIncremental();
  check(clockTiming() == loaded, "committed clock load lost its RC invalidation");
  tv.syncFromAuthoritativeSta();
  check(clockTiming() == loaded, "resized clock load differs from full propagation");
}

void checkSupplyCases(const fs::path& work_dir, const fs::path& lef, const fs::path& lib) {
  const auto def = work_dir / "supply.def", sdc = work_dir / "supply.sdc";
  for (bool special : {true, false}) {
    std::string netlist = ieco::test::kCheckCoverageDef;
    netlist.replace(netlist.find("DFF_MIN_B"), 9, "DFF_MIN_A");
    const std::string loads = "( u_ff_a SE ) ( u_ff_b SE )";
    netlist.erase(netlist.find(loads), loads.size());
    if (special) {
      netlist.insert(netlist.find("NETS 6"), "SPECIALNETS 1 ;\n  - VSS " + loads + " + USE GROUND ;\nEND SPECIALNETS\n");
    } else {
      netlist.replace(netlist.find("NETS 6"), 6, "NETS 7");
      netlist.insert(netlist.find("END NETS"), "  - VDD " + loads + " + USE POWER ;\n");
    }
    writeText(def, netlist);
    const std::string opposite = special ? "1" : "0";
    writeText(sdc, std::string(ieco::test::kCheckCoverageSdc) +
                   "set_case_analysis " + opposite + " [get_ports ctrl]\n" +
                   "set_case_analysis " + opposite + " [get_pins u_ff_b/SE]\n");
    dmInst->reset();
    dmInst->init("");
    check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true) && dmInst->readDef(def.string()),
          "read supply-tied FFs");
    dmInst->get_config().set_sdc_path(sdc.string());
    check(dmInst->readLib({lib.string()}) &&
              STAI.initSTA({{"-temp_directory_path", (work_dir / "supply_sta").string()}}), "read supply constraints");
    STAI.runSTA();
    ieco::EcoSession session;
    auto& dv = session.design();
    auto& tv = session.timing();
    check(dv.attachFromCurrentIdm() && tv.attachFromCurrentIsta(), "attach supply-tied FFs");
    const auto a = dv.findInst("u_ff_a"), b = dv.findInst("u_ff_b"), se = dv.findInstPin(a, "SE");
    const auto supply = dv.pinNet(se);
    check(special ? supply == ieco::kInvalidId : dv.isNetAlive(supply) && dv.netName(supply) == "VDD",
          "unexpected live supply connectivity");
    auto verify = [&](ieco::InstId ff, bool high) {
      const auto q = dv.findInstPin(ff, "Q"), d = dv.findInstPin(ff, "D");
      nearNs(tv.pinArrival(q, late, rise), high ? .020 : .050, "supply-controlled launch");
      nearNs(tv.pinSlack(d, early, rise), high ? -.040 : .020, "supply-controlled hold");
    };
    tv.updateIncremental();
    verify(a, !special);
    verify(b, special);  // Pin-level SDC overrides the physical tie.
    if (special) {
      tv.syncFromAuthoritativeSta();
      tv.updateIncremental();
      verify(a, false);
      verify(b, true);
    } else {
      check(dv.disconnectPin(se) && dv.flushToIdb(), "flush disconnected regular supply");
      tv.updateIncremental();
      const auto q = dv.findInstPin(a, "Q");
      nearNs(tv.pinArrival(q, late, rise), .050, "floating SE retains slow launch after flush");
      nearNs(tv.pinArrival(q, early, rise), .020, "floating SE retains fast launch after flush");
      tv.syncFromAuthoritativeSta();
      tv.updateIncremental();
      nearNs(tv.pinArrival(q, late, rise), .050, "sync must not restore VDD on floating SE");
      nearNs(tv.pinArrival(q, early, rise), .020, "sync must leave both SE alternatives enabled");
      check(dv.connectPin(se, supply) && dv.flushToIdb(), "flush reconnected regular supply");
      tv.syncFromAuthoritativeSta();
      tv.updateIncremental();
      verify(a, true);
      verify(b, false);
    }
    ieco::EcoTransaction tx(dv);
    if (!special) check(dv.disconnectPin(se), "disconnect regular supply");
    check(dv.connectPin(se, dv.findNet("ctrl")), "connect supply-tied SE to signal");
    tv.updateIncremental();
    verify(a, special);
    tx.rollback();
    tv.updateIncremental();
    check(dv.pinNet(se) == supply, "restore original supply connection");
    verify(a, !special);
    verify(b, special);
    session.flushAllAndDetach();
    STAI.destroySTA();
  }
}

void checkClockAnnotations(const fs::path& work_dir, const fs::path& lef, const fs::path& lib) {
  const auto def = work_dir / "clock_pins.def", sdc = work_dir / "clock_pins.sdc";
  std::string netlist = ieco::test::kCheckCoverageDef;
  auto replace = [&](const std::string& from, const std::string& to) {
    netlist.replace(netlist.find(from), from.size(), to);
  };
  replace("LINK_BUF", "CLK_BUF");
  replace("DFF_MIN_A", "DFF_RF_BOTH");
  replace("DFF_MIN_B", "DFF_RF_BOTH");
  replace("( u_buf A )", "");
  replace("( u_ff_a CK ) ( u_ff_b CK )", "( u_buf A )");
  replace("COMPONENTS 3", "COMPONENTS 4");
  replace("END COMPONENTS", "  - mid CLK_BUF + PLACED ( 7000 0 ) N ;\nEND COMPONENTS");
  replace("NETS 6", "NETS 7");
  replace("( u_buf Y )", "( u_buf Y ) ( mid A )");
  replace("END NETS", "  - branch ( mid Y ) ( u_ff_a CK ) ( u_ff_b CK ) ;\nEND NETS");
  writeText(def, netlist);
  writeText(sdc, R"SDC(create_clock -name ROOT -period 1000 [get_ports clk]
create_generated_clock -name DIV -source [get_ports clk] -divide_by 2 [get_pins u_buf/Y]
set_input_delay -clock DIV 50 [get_ports din]
set_clock_latency 80 [get_pins mid/Y]
set_clock_uncertainty 15 [get_pins mid/Y]
set_clock_latency 130 [get_pins u_ff_a/CK]
set_clock_uncertainty 35 [get_pins u_ff_a/CK]
)SDC");
  dmInst->reset();
  dmInst->init("");
  check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true) && dmInst->readDef(def.string()),
        "load annotated clock network");
  dmInst->get_config().set_sdc_path(sdc.string());
  check(dmInst->readLib({lib.string()}) &&
            STAI.initSTA({{"-temp_directory_path", (work_dir / "clock_pins_sta").string()}}), "read clock constraints");
  STAI.runSTA();
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attachFromCurrentIdm() && tv.attachFromCurrentIsta(), "attach annotated clock network");
  const auto a = dv.findInst("u_ff_a"), b = dv.findInst("u_ff_b");
  tv.setPropagatedClock(false);
  tv.updateIncremental();
  auto divTiming = [&] {
    std::vector<float> values;
    for (auto ff : {a, b}) {
      const auto q = dv.findInstPin(ff, "Q"), d = dv.findInstPin(ff, "D");
      check(tv.isStartpointPin(q) && tv.isEndpointPin(d), "missing DIV boundaries");
      for (auto mode : {late, early}) {
        values.push_back(tv.pinArrival(q, mode, rise));
        values.push_back(tv.pinSlack(d, mode, rise));
      }
    }
    for (float value : values) check(std::isfinite(value), "missing finite DIV timing");
    return values;
  };
  const auto baseline = divTiming();
  {
    ieco::EcoTransaction tx(dv);
    check(dv.destroyInst(dv.findInst("u_buf")), "remove DIV source");
    tv.updateIncremental();
    for (auto ff : {a, b}) {
      const auto q = dv.findInstPin(ff, "Q"), d = dv.findInstPin(ff, "D");
      check(dv.pinNet(dv.findInstPin(ff, "CK")) == dv.findNet("branch"), "changed downstream clock net");
      check(!tv.isStartpointPin(q) && !tv.isEndpointPin(d), "removed DIV source retained boundaries");
      for (auto mode : {late, early})
        check(!std::isfinite(tv.pinArrival(q, mode, rise)) && !std::isfinite(tv.pinSlack(d, mode, rise)),
              "removed DIV source retained timing");
    }
    tx.rollback();
  }
  tv.updateIncremental();
  check(divTiming() == baseline, "DIV rollback changed launch or capture timing");
  const auto extra = addGate(dv, "extra_buf", "CLK_BUF", dv.findNet("branch"));
  const auto fresh = addRegister(dv, "div_ff", "DFF_RF_BOTH", extra);
  tv.updateIncremental();
  auto& db = STADM.getDatabase();
  ista::TimingStateQuery query(db);
  const auto edge = ista::TransType::kRise;
  auto required = [&](ieco::InstId ff, CornerMode mode) { return tv.pinRequired(dv.findInstPin(ff, "D"), mode, rise); };
  for (auto mode : {late, early}) {
    const auto analysis = mode == late ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
    const auto capture = mode == late ? ista::AnalysisType::kMin : ista::AnalysisType::kMax;
    for (auto ff : {a, b, fresh}) {
      const std::string reference = ff == a ? "u_ff_a:CK" : "u_ff_b:CK";
      const auto latency = query.getClockArrival(reference, "DIV", analysis, edge, edge);
      const auto unc = ista::clockPinValues(db, reference, "DIV", capture, edge, analysis, edge).uncertainty;
      nearNs(latency * 1e-9, ff == a ? .130 : .080, "authoritative pin latency");
      nearNs(unc * 1e-9, ff == a ? .035 : .015, "authoritative pin uncertainty");
      nearNs(tv.pinArrival(dv.findInstPin(ff, "Q"), mode, rise), latency + .020, "annotated launch");
      const auto delta = latency - .080 + (mode == late ? -1 : 1) * (unc - .015);
      nearNs(required(ff, mode) - required(b, mode), delta, "annotated capture");
    }
  }
  check(required(fresh, late) > 2e-9f, "primary clock leaked past generated root to ECO register");
  const auto ck = dv.findInstPin(a, "CK");
  const auto original = required(a, late);
  check(dv.disconnectPin(ck) && dv.connectPin(ck, extra), "reroute annotated register");
  tv.updateIncremental();
  nearNs(tv.pinArrival(dv.findInstPin(a, "Q"), late, rise), .150, "rerouted pin latency");
  check(required(a, late) == original, "reroute lost pin-specific capture uncertainty");
  session.flushAllAndDetach();
  STAI.destroySTA();
}

void testConditionalModels(const fs::path& work_dir) {
  using namespace ieco::test;
  const auto lef = work_dir / "conditional.lef", def = work_dir / "conditional.def", sdc = work_dir / "conditional.sdc";
  const auto max = work_dir / "conditional_max.lib", min = work_dir / "conditional_min.lib";
  std::string gates;
  for (const std::string name : {"CLK_BUF", "CLK_INV", "CLK_AMBIG", "TIE_HIGH", "TIE_LOW", "TRI_LOW", "TRI_HIGH"}) {
    gates += "MACRO " + name + R"LEF(
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END )LEF" + name + "\n";
  }
  auto macros = checkCoverageLef(gates);
  const auto begin = macros.find("MACRO DFF_R_ONLY");
  auto clone = macros.substr(begin, macros.find("MACRO DFF_WHEN") - begin);
  const std::string base = "DFF_R_ONLY";
  clone.insert(clone.rfind(base) + base.size(), "_X2");
  clone.insert(clone.find(base) + base.size(), "_X2");
  macros.insert(begin, clone);
  writeText(lef, macros);
  std::string netlist = kCheckCoverageDef;
  netlist.replace(netlist.find("PINS 3"), 6, "PINS 6");
  netlist.replace(netlist.find("NETS 6"), 6, "NETS 9");
  for (const std::string name : {"se0", "se1", "clk2"}) {
    netlist.insert(netlist.find("END PINS"), "  - " + name + " + NET " + name +
                   " + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 3000 ) N ;\n");
    netlist.insert(netlist.find("END NETS"), "  - " + name + " ( PIN " + name + " ) ;\n");
  }
  for (auto pos = netlist.find("ctrl"); pos != std::string::npos; pos = netlist.find("ctrl"))
    netlist.replace(pos, 4, "SE");
  writeText(def, netlist);
  writeText(max, conditionalLib(false));
  writeText(min, conditionalLib(true));
  for (bool native : {false, true}) {
    for (bool se : {false, true}) {
      dmInst->reset();
      dmInst->init("");
      check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true) && dmInst->readDef(def.string()),
            "load conditional FF design");
      writeText(sdc, std::string(kCheckCoverageSdc) + "set_case_analysis " + (se ? "1" : "0") + " [get_ports SE]\n"
                     "set_case_analysis 0 [get_ports se0]\nset_case_analysis 1 [get_ports se1]\n"
                     "create_clock -period 1500 [get_ports clk2]\n");
      dmInst->get_config().set_sdc_path(sdc.string());
      std::map<std::string, std::any> cfg{{"-temp_directory_path", (work_dir / "conditional_sta").string()}};
      std::vector<std::string> libs{max.string()};
      if (native) {
        libs.push_back(min.string());
        cfg["-min_lib_paths"] = std::vector<std::string>{min.string()};
      }
      check(dmInst->readLib(libs) && STAI.initSTA(cfg), "read conditional FF models");
      STAI.runSTA();
      ieco::EcoSession session;
      auto& dv = session.design();
      auto& tv = session.timing();
      check(dv.attachFromCurrentIdm() && tv.attachFromCurrentIsta(), "attach conditional FF models");
      if (!native) {
        const auto invalid = work_dir / "ff_data.lib";
        const std::string ff_data = R"LIB(library(ff_data) {
          delay_model:table_lookup; time_unit:"1ps"; capacitive_load_unit(1,pf);
          cell(DFF_MIN_B) { ff(IQ,IQN){clocked_on:"CK"; next_state:"D";}
            pin(CK){direction:input; clock:true;} pin(D){direction:input;}
            pin(Q){direction:output; function:"IQ";
              timing(){related_pin:"D"; timing_type:combinational; timing_sense:positive_unate;
                cell_rise(scalar){values("99");} cell_fall(scalar){values("99");}}}}
        )LIB";
        writeText(invalid, ff_data + "}");
        check(!tv.loadMinCornerLiberty({invalid.string()}) && !tv.hasDualCorner(),
              "non-propagating FF data arc must not activate dual corner");
        const auto mixed = work_dir / "ff_data_mixed.lib";
        writeText(mixed, ff_data + R"LIB(cell(LINK_BUF){pin(A){direction:input;} pin(Y){direction:output;
          timing(){related_pin:"A"; timing_type:combinational; timing_sense:positive_unate;
            cell_rise(scalar){values("11");} cell_fall(scalar){values("12");}}}}})LIB");
        check(tv.loadMinCornerLiberty({mixed.string()}), "install valid buffer alongside invalid FF");
        const auto qb = dv.findInstPin(dv.findInst("u_ff_b"), "Q");
        nearNs(tv.pinArrival(qb, early, rise), .020, "invalid FF data must preserve inherited rising launch");
        nearNs(tv.pinArrival(qb, early, RiseFall::kFall), .045, "invalid FF data must preserve inherited falling launch");
        check(tv.loadMinCornerLiberty({min.string()}), "load conditional early models");
      }
      const auto ff = dv.findInst("u_ff_a"), d = dv.findInstPin(ff, "D"), q = dv.findInstPin(ff, "Q");
      nearNs(tv.pinSlack(d, early, rise), se ? -.020 : .020, "conditional rising hold");
      nearNs(tv.pinSlack(d, early, RiseFall::kFall), se ? -.010 : .010, "inherited conditional falling hold");
      for (auto m : {early, late}) {
        nearNs(tv.pinArrival(q, m, rise), se ? .020 : .050, "conditional launch");
        nearNs(tv.pinArrival(q, m, RiseFall::kFall), se ? .025 : .055, "conditional falling launch");
      }
      const auto b = dv.findInst("u_ff_b"), qb = dv.findInstPin(b, "Q");
      nearNs(tv.pinSlack(dv.findInstPin(b, "D"), early, rise), -.015, "conditional min cannot displace unconditional hold");
      nearNs(tv.pinArrival(qb, early, rise), .020, "incomplete D -> Q must retain CK rise");
      nearNs(tv.pinArrival(qb, early, RiseFall::kFall), .045, "incomplete D -> Q must retain CK fall");
      check(!tv.predictCellArc(dv.instMaster(b), "D", "Q", 0, 20e-12f, early).valid, "rejected min arc installed");
      if (se) checkLiveCases(session);
      if (native && se) checkEditedBoundaries(dv, tv);
      if (native && !se) checkRiseOnlyClock(dv, tv);
      if (!native && !se) checkLiveClocks(session);
      session.flushAllAndDetach();
      STAI.destroySTA();
    }
  }
  checkSupplyCases(work_dir, lef, max);
  checkClockAnnotations(work_dir, lef, max);
}

void testTransitionCoverage(const fs::path& work_dir) {
  using namespace ieco::test;
  const auto lef = work_dir / "edges.lef", def = work_dir / "edges.def", sdc = work_dir / "edges.sdc";
  const auto max = work_dir / "edges_max.lib", min = work_dir / "edges_min.lib";
  writeText(lef, checkCoverageLef(feedbackLef()));
  writeText(def, kCheckCoverageDef);
  writeText(sdc, std::string(kCheckCoverageSdc) + "set_input_delay -clock clk -rise 200 [get_ports ctrl]\n"
                                                  "set_input_delay -clock clk -fall 10 [get_ports ctrl]\n");
  auto library = [](bool is_min) {
    std::string cells;
    for (const std::string name : {"DUAL_EDGE", "NO_DELAY", "RISE_LAUNCH", "MULTI_HOLD", "MULTI_AUX"}) {
      const bool multi = name.starts_with("MULTI");
      cells += "  cell (" + name + R"LIB() {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (AUX) { direction : input; clock : true; }
    pin (CTRL) { direction : input; }
    pin (D) { direction : input;
)LIB";
      if (multi && is_min) {
        cells += R"LIB(      timing () { related_pin : "CK"; timing_type : hold_rising;
          rise_constraint (scalar) { values ("80"); } }
)LIB";
      } else if (multi) {
        // Make each inherited check determine the worst slack on one data transition.
        auto constraint = [&](const std::string& pin, const std::string& type, int r, int f) {
          cells += "      timing () { related_pin : \"" + pin + "\"; timing_type : " + type + ";\n"
                   "        rise_constraint (scalar) { values (\"" + std::to_string(r) + "\"); }\n"
                   "        fall_constraint (scalar) { values (\"" + std::to_string(f) + "\"); } }\n";
        };
        constraint("CK", "hold_rising", 190, 60);
        constraint("CK", "hold_falling", name == "MULTI_HOLD" ? 640 : 10, 10);
        constraint("CK", "removal_rising", 10, name == "MULTI_AUX" ? 120 : 10);
        constraint("AUX", "hold_rising", name == "MULTI_AUX" ? 100 : 10, 10);
      }
      cells += "    }\n    pin (Q) { direction : output; function : \"IQ\";\n";
      if (!multi) {
        cells += R"LIB(      timing () { related_pin : "CK"; timing_type : rising_edge; timing_sense : non_unate;
)LIB";
        if (name == "DUAL_EDGE") {
          cells += is_min ? R"(cell_rise(scalar){values("90");} cell_fall(scalar){values("90");})"
                          : R"(cell_rise(scalar){values("20");} cell_fall(scalar){values("700");})";
        } else if (name == "RISE_LAUNCH") {
          cells += R"(cell_rise(scalar){values("25");})";
        }
        cells += "}\n";
        if (!is_min && name == "DUAL_EDGE")
          cells += R"LIB(      timing () { related_pin : "CK"; timing_type : falling_edge; timing_sense : non_unate;
            cell_rise(scalar){values("40");} cell_fall(scalar){values("30");} }
)LIB";
      }
      cells += "    }\n  }\n";
    }
    std::string arcs = R"(timing(){related_pin:"A"; timing_type:combinational; timing_sense:positive_unate;)";
    arcs += is_min ? R"(cell_rise(scalar){values("90");} cell_fall(scalar){values("90");}})"
                   : R"LIB(cell_rise(scalar){values("20");} cell_fall(scalar){values("70");}}
      timing(){related_pin:"A"; timing_type:combinational; timing_sense:negative_unate;
        cell_rise(scalar){values("40");} cell_fall(scalar){values("30");}})LIB";
    auto lib = checkCoverageLib(is_min ? "edges_min" : "edges_max", false,
                                is_min ? CheckCoverage::kRiseOnlyHold : CheckCoverage::kBoth, 20, cells, arcs);
    if (is_min) {
      const auto partial = checkConstraints("hold_rising", false);
      lib.replace(lib.find(partial), partial.size(),
                  R"(timing(){related_pin:"CK"; timing_type:hold_rising; rise_constraint(scalar){values("80");}})");
    } else {
      lib.insert(lib.find("direction : input;") + std::string_view("direction : input;").size(), " capacitance : 0.003;");
    }
    return lib;
  };
  writeText(max, library(false));
  writeText(min, library(true));
  dmInst->reset();
  dmInst->init("");
  check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true) && dmInst->readDef(def.string()),
        "load transition coverage fixture");
  dmInst->get_config().set_sdc_path(sdc.string());
  const auto temp = (work_dir / "edges_sta").string();
  check(dmInst->readLib({max.string()}) && STAI.initSTA({{"-temp_directory_path", temp}}), "initialize edge models");
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attachFromCurrentIdm(), "attach transition design");
  const auto tx = dv.beginTransaction();
  auto add = [&](const std::string& name) {
    const auto inst = dv.createInst(name, dv.findMaster(name), {7000, 0});
    auto wire = [&](const std::string& term, ieco::NetId net) {
      const auto pin = dv.findInstPin(inst, term);
      check(dv.connectPin(pin, net), "wire " + name + "/" + term);
      return pin;
    };
    if (name == "LINK_BUF") {
      wire("A", dv.findNet("ctrl"));
      return wire("Y", dv.createNet("other_y"));
    }
    wire("CK", dv.findNet("clk"));
    if (name.starts_with("MULTI")) {
      wire("AUX", dv.findNet("clk"));
      return wire("D", dv.findNet("din"));
    }
    return wire("Q", dv.createNet(name + "_q"));
  };
  const auto dual = add("DUAL_EDGE"), empty = add("NO_DELAY"), partial = add("RISE_LAUNCH");
  const auto multi = add("MULTI_HOLD"), aux = add("MULTI_AUX"), other_y = add("LINK_BUF");
  const auto y = dv.findInstPin(dv.findInst("u_buf"), "Y"), a = dv.findInstPin(dv.findInst("u_buf"), "A");
  const auto b_d = dv.findInstPin(dv.findInst("u_ff_b"), "D");
  const auto fall = RiseFall::kFall;
  check(tv.attachFromCurrentIsta(), "attach max transition models");
  checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", true);
  const float inherited = tv.pinSlack(b_d, early, fall);
  auto arrivals = [&] {
    std::vector<float> values;
    for (auto pin : {dual, y, other_y})
      for (auto m : {early, late})
        for (auto rf : {rise, fall}) values.push_back(tv.pinArrival(pin, m, rf));
    return values;
  };
  const auto max_only = arrivals();
  check(std::isfinite(inherited), "finite max falling hold slack");
  auto verify = [&] {
    check(tv.hasDualCorner(), "usable min hold checks establish dual corner");
    check(arrivals() == max_only, "partial clock edge and sense overrides must retain max delays");
    checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", false);
    nearNs(tv.pinSlack(b_d, early, rise), -.030, "B uses 80 ps min rising hold");
    nearNs(tv.pinSlack(b_d, early, fall), inherited * 1e9, "B inherits the max falling hold constraint");
    nearNs(tv.pinSlack(multi, early, rise), -.090, "CK falling-edge hold survives on D");
    nearNs(tv.pinSlack(multi, early, fall), -.010, "CK rising-edge hold inherits its fall table");
    nearNs(tv.pinSlack(aux, early, rise), -.050, "AUX hold survives on D");
    nearNs(tv.pinSlack(aux, early, fall), -.070, "CK removal survives on D");
    check(!tv.isStartpointPin(empty) && tv.isStartpointPin(partial) && tv.isStartpointPin(dual),
          "only launch arcs with usable tables seed startpoints");
    for (auto m : {early, late}) {
      check(!std::isfinite(tv.pinArrival(empty, m, rise)) && !std::isfinite(tv.pinArrival(empty, m, fall)),
            "tableless launch has no arrivals");
      nearNs(tv.pinArrival(partial, m, rise), .025, "rise-only launch");
      check(!std::isfinite(tv.pinArrival(partial, m, fall)), "rise-only launch cannot seed fall");
      // The falling trigger launches at 500 ps. Each trigger wins one output in each corner.
      nearNs(tv.pinArrival(dual, m, rise), m == early ? .020 : .540, "dual-edge Q rise");
      nearNs(tv.pinArrival(dual, m, fall), m == early ? .530 : .700, "dual-edge Q fall");
      nearNs(tv.pinArrival(y, m, rise), m == early ? .070 : .090, "both senses reach Y rise");
      nearNs(tv.pinArrival(y, m, fall), m == early ? .080 : .120, "both senses reach Y fall");
      nearNs(tv.pinArrival(other_y, m, rise), m == early ? .050 : .220, "asymmetric input to Y rise");
      nearNs(tv.pinArrival(other_y, m, fall), m == early ? .080 : .230, "asymmetric input to Y fall");
      check(std::abs(tv.pinInputCap(a, m) - 3e-15f) < 1e-18f, "omitted min capacitance inherits max");
    }
    tv.detach();
  };
  check(tv.loadMinCornerLiberty({min.string()}), "load separate transition models");
  verify();
  STAI.destroySTA();
  check(dmInst->readLib({max.string(), min.string()}) &&
            STAI.initSTA({{"-temp_directory_path", temp}, {"-min_lib_paths", std::vector<std::string>{min.string()}}}) &&
            tv.attachFromCurrentIsta(), "attach native transition models");
  verify();

  // A nonempty table can still fail evaluation. A seeded launch then has no finite path.
  auto invalid = STADM.getDatabase();
  auto& arcs = invalid.liberty().get_cell_map().at("RISE_LAUNCH").get_cell_arc_list();
  for (auto& arc : arcs)
    for (auto& variant : arc.get_timing_arc_list())
      variant.get_delay_table_map().at(ista::TransType::kRise).set_value_list({std::numeric_limits<double>::quiet_NaN()});
  check(tv.attachFromIsta(&invalid, nullptr) && tv.isStartpointPin(partial), "seed invalid launch prediction");
  for (auto m : {early, late})
    check(!std::isfinite(tv.pinArrival(partial, m, rise)), "invalid launch prediction cannot become a zero-delay path");
  tv.detach();
  dv.rollbackTransaction(tx);
  session.flushAllAndDetach();
  STAI.destroySTA();
}

void testCheckCoverageAndFeedback(const fs::path& work_dir) {
  using namespace ieco::test;
  const auto lef = work_dir / "checks.lef", def = work_dir / "checks.def", sdc = work_dir / "checks.sdc";
  const auto max = work_dir / "checks_max.lib", min = work_dir / "checks_min.lib";
  writeText(lef, checkCoverageLef(feedbackLef()));
  writeText(def, kCheckCoverageDef);
  writeText(sdc, std::string(kCheckCoverageSdc) + "set_input_delay -clock clk 500 [get_ports ctrl]\n");
  writeText(max, checkCoverageLib("max_checks", false, CheckCoverage::kBoth, 20, feedbackLib() + cornerCells(false),
                                  checkTimingArc("A", "combinational")));
  writeText(min, checkCoverageLib("min_checks", true, CheckCoverage::kRiseOnlyHold, 20, cornerCells(true)));
  dmInst->reset();
  dmInst->init("");
  check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true), "checks LEF");
  check(dmInst->readDef(def.string()), "checks DEF");
  dmInst->readLib({max.string()});
  dmInst->get_config().set_sdc_path(sdc.string());
  check(STAI.initSTA({{"-temp_directory_path", (work_dir / "checks_sta").string()}}), "checks iSTA initialization");
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attachFromCurrentIdm(), "attach timing check design");
  const auto tx = dv.beginTransaction();
  const auto mixed = dv.createInst("mixed", dv.findMaster("MIXED_FF"), {7000, 0});
  const auto d = dv.findInstPin(mixed, "D"), din = dv.findNet("din");
  check(dv.connectPin(d, din) && dv.connectPin(dv.findInstPin(mixed, "CK"), dv.findNet("clk")),
        "wire mixed setup/removal endpoint");
  check(tv.attachFromCurrentIsta(), "attach timing check fixture");
  checkSequentialPair(dv, tv, check, "DFF_RF_BOTH", "DFF_R_ONLY", false);
  checkSequentialPair(dv, tv, check, "DFF_RF_BOTH", "DFF_WHEN", false);
  checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", true);
  checkSequentialPair(dv, tv, check, "LAT_BOTH", "LAT_NEG_SENSE", true);
  checkSequentialPair(dv, tv, check, "LAT_BOTH", "LAT_RISE_ONLY", false);
  const auto rise_only = dv.findMaster("LAT_RISE_ONLY");
  check(tv.equivMasters(rise_only) == std::vector<ieco::MasterId>{rise_only},
        "rise-only transparent latch must be a singleton");
  const auto buf = dv.findMaster("LINK_BUF");
  check(tv.isMasterBuffer(buf), "ordinary max-corner buffer");
  check(tv.loadMinCornerLiberty({min.string()}) && tv.hasDualCorner(), "load asymmetric min-corner hold checks");
  checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", false);
  for (const std::string name : {"LAT_BOTH", "LAT_MIN_ONLY", "LAT_NEG_SENSE", "LAT_RISE_ONLY"}) {
    const auto mid = dv.findMaster(name);
    check(tv.isMasterSequential(mid) && tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid},
          name + " must be isolated by per-corner D -> Q coverage and sense");
  }
  nearNs(tv.pinSlack(d, late, rise), 0.935, "1 ns period minus 50 ps input delay and 15 ps setup");
  nearNs(tv.pinSlack(d, early, rise), -0.130, "50 ps input delay minus 180 ps removal");
  tv.setNetRcTreeForCorner(early, {din, {dv.netDriverPin(din), d}, {0.0, 20e-15}, {{0, 1, 1000.0, 0.0}}});
  tv.updateIncremental();
  nearNs(tv.pinSlack(d, early, rise), -0.110, "70 ps incremental arrival minus 180 ps removal");
  check(tv.isPinThreeState(dv.findInstPin(dv.findInst("u_buf"), "Y")) && !tv.isMasterBuffer(buf) &&
            tv.equivMasters(buf) == std::vector<ieco::MasterId>{buf}, "early-only three-state arc isolates buffer");
  tv.detach();
  dv.rollbackTransaction(tx);
  checkLatchFeedback(dv, tv, true);
  checkLatchFeedback(dv, tv, false);
  checkDownstreamLatch(dv, tv);
  checkTransparentLatchRequired(dv, tv);
  checkMinOnlyHold(dv, tv);
  checkMultiOutputLatch(dv, tv);
  checkLaunchEquivalence(dv, tv);
  checkPartialMinModels(work_dir, max, dv, tv);
  session.flushAllAndDetach();
  STAI.destroySTA();
}

void checkSequentialOverridePriority(ieco::DesignView& dv) {
  const auto ff = dv.findInst("u_ff");
  const auto icg = dv.findInst("u_icg");
  std::vector<int8_t> primary(dv.numMasters(), -1), secondary(dv.numMasters(), -1);
  primary[dv.instMaster(ff)] = 1;
  secondary[dv.instMaster(ff)] = 0;
  secondary[dv.instMaster(icg)] = 0;
  dv.setMasterSequentialOverrides(&primary, primary);
  dv.setMasterSequentialOverrides(&secondary, secondary);
  check(dv.isInstSequential(ff) && !dv.isInstSequential(icg), "secondary fills only unmodeled masters");
  dv.setMasterSequential(dv.instMaster(ff), false);
  dv.setMasterSequentialOverrides(&primary, primary);
  check(!dv.isInstSequential(ff), "manual override survives primary refresh");
  dv.clearMasterSequentialOverrides(nullptr);
  check(dv.isInstSequential(ff), "primary refresh preserves attachment order");
  dv.clearMasterSequentialOverrides(&primary);
  check(!dv.isInstSequential(ff) && !dv.isInstSequential(icg), "secondary takes over both masters");
  dv.clearMasterSequentialOverrides();
}

void checkSequentialOverrideReattach(ieco::DesignView& dv, ieco::TimingView& tv_a) {
  // A classifies both DFFs as sequential, B classifies neither, and LEF marks only DFF_CLK.
  auto db_b = STADM.getDatabase();
  for (const auto* name : {"DFF_SIGCLK", "DFF_CLK"}) {
    auto& cell = db_b.liberty().get_cell_map().at(name);
    cell.set_is_sequential(false);
    cell.get_sequential_groups().clear();
    cell.get_check_arc_list().clear();
  }
  // The iSTA reader also sets this flag from setup/hold checks. Exercise clock-arc inference alone.
  for (const auto* name : {"TIMING_REG_X1", "TIMING_REG_X2"}) {
    db_b.liberty().get_cell_map().at(name).set_is_sequential(false);
  }
  ieco::TimingView tv_b(dv, dv.eventBus());
  auto a_wins = [&] {
    return dv.isInstSequential(dv.findInst("u_ff")) && dv.isInstSequential(dv.findInst("u_ff_clk"));
  };
  check(tv_a.attachFromCurrentIsta(), "attach sequential view A");
  check(tv_b.attachFromIsta(&db_b, nullptr), "attach combinational view B");
  check(a_wins(), "A wins after B attaches");
  check(tv_a.attachFromIsta(&STADM.getDatabase(), nullptr), "reattach A in place");
  check(a_wins(), "A retains priority after reattachment");
  check(dv.resyncFromIdb(), "resync conflicting iSTA views");
  check(a_wins(), "A retains priority after iDB resync");
  tv_a.detach();
  check(!dv.isInstSequential(dv.findInst("u_ff")) && !dv.isInstSequential(dv.findInst("u_ff_clk")),
        "B takes over after A detaches");
  ieco::test::checkTimingOnlyRegisters(dv, tv_b, check);
  tv_b.detach();
  ieco::test::checkLefClassification(dv, tv_b, check);
}

std::string cornerRoleLib(const std::string& name, bool override_outputs, bool three_state, bool arc_only = false) {
  using namespace ieco::test;
  std::string lib = kClassificationLib;
  lib.resize(lib.find("  bus_naming_style"));
  lib.replace(lib.find("classification_lib"), std::string_view("classification_lib").size(), name);
  lib += R"LIB(  cell (DUAL) {
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (Y) { direction : output;
)LIB";
  if (override_outputs) {
    lib += "      function : \"D\";\n" + checkTimingArc("D", "combinational");
  } else {
    lib += checkTimingArc("CK", "rising_edge");
  }
  lib += "    }\n    pin (Z) { direction : output; function : \"D\";\n";
  if (three_state) lib += "      three_state : \"!CK\";\n";
  if (arc_only) lib += "      timing () { related_pin : \"CK\"; timing_type : three_state_enable; }\n";
  if (!override_outputs) lib += checkTimingArc("D", "combinational");
  lib += "    }\n  }\n  cell (LINK_BUF) {\n";
  if (override_outputs) lib += "    clock_gating_integrated_cell : latch_posedge;\n";
  lib += override_outputs ? "    pin (A) { direction : input; clock : true; }\n" : "    pin (A) { direction : input; }\n";
  lib += "    pin (Y) { direction : output; function : \"A\";\n";
  return lib + checkTimingArc("A", "combinational") + "    }\n  }\n}\n";
}

void checkMixedOutputCorners(const fs::path& work_dir, ieco::DesignView& dv, ieco::TimingView& tv) {
  using namespace ieco::test;
  const auto max = work_dir / "data_max.lib", partial = work_dir / "partial_min.lib", gate = work_dir / "gate_min.lib";
  std::string header = kClassificationLib;
  header.resize(header.find("  bus_naming_style"));
  header += "  cell (DUAL) {\n";
  const std::string pins = R"LIB(    pin (CK) { direction : input; clock : true; }
    pin (VDD) { direction : input; }
    pin (PAD) { direction : input; }
    pin (SE) { direction : input; }
    pin (D) { direction : input; }
    pin (Y) { direction : output;
)LIB";
  const std::string data = R"LIB(      function : "D";
      timing () { related_pin : "D"; timing_type : combinational; timing_sense : positive_unate;
)LIB";
  const std::string transition = R"LIB(        rise_transition (delay_lut) { values ("10, 10", "10, 10"); }
        fall_transition (delay_lut) { values ("10, 10", "10, 10"); }
      }
    }
)LIB";
  writeText(max, header + pins + "      max_transition : 1; max_capacitance : 0.001; max_fanout : 0.5;\n" + data + R"LIB(        cell_rise (delay_lut) { values ("20, 20", "20, 20"); }
        cell_fall (delay_lut) { values ("20, 20", "20, 20"); }
)LIB" + transition + R"LIB(    pin (Z) { direction : output; function : "D"; three_state : "!CK"; }
  }
  cell (LINK_BUF) {
    pin (A) { direction : input; }
    pin (Y) { direction : output; function : "A";
)LIB" + checkTimingArc("A", "combinational") + "    }\n  }\n}\n");
  writeText(partial, header + pins + data + transition + "    pin (Z) { direction : output; function : \"D\"; three_state : \"!CK\";\n" +
                         checkTimingArc("D", "combinational") + "    }\n  }\n}\n");
  writeText(gate, header + "    clock_gating_integrated_cell : latch_posedge;\n" + pins +
                      checkTimingArc("CK", "combinational") + "    }\n  }\n}\n");
  check(dmInst->readLib({max.string()}) &&
            STAI.initSTA({{"-temp_directory_path", (work_dir / "mixed_output_sta").string()}}),
        "initialize mixed output roles");
  const auto dual = dv.findInst("dual"), mid = dv.instMaster(dual);
  const auto d = dv.findInstPin(dual, "D"), y = dv.findInstPin(dual, "Y"), z = dv.findInstPin(dual, "Z");
  const auto endpoint = outputPin(dv, "y"), din = dv.findNet("din");
  check(tv.attachFromCurrentIsta(), "attach mixed output roles");
  for (const std::string source : {"VDD", "PAD"}) {
    const auto invalid = work_dir / ("invalid_" + source + ".lib");
    writeText(invalid, header + pins + checkTimingArc(source, "combinational") + "    }\n  }\n}\n");
    check(!tv.loadMinCornerLiberty({invalid.string()}) && !tv.hasDualCorner(),
          "physical " + source + " cannot drive an early timing arc");
  }
  for (bool conditional : {false, true}) {
    auto arc = checkTimingArc("CK", "combinational", 20, conditional);
    if (conditional) arc.insert(arc.find("cell_rise"), "when : \"SE\"; ");
    const auto path = work_dir / (conditional ? "gate_conditional.lib" : "gate_rise.lib");
    const auto candidate = header + "    clock_gating_integrated_cell : latch_posedge;\n" + pins + arc + "    }\n  }\n";
    writeText(path, candidate + "}\n");
    check(!tv.loadMinCornerLiberty({path.string()}) && !tv.hasDualCorner(), "incomplete gate cannot activate early timing");
    const auto mixed = work_dir / (conditional ? "mixed_conditional.lib" : "mixed_rise.lib");
    writeText(mixed, candidate + "  cell (LINK_BUF) { pin(A){direction:input;} pin(Y){direction:output;\n" +
                         checkTimingArc("A", "combinational") + "}}\n}\n");
    check(tv.loadMinCornerLiberty({mixed.string()}) && tv.hasDualCorner() && tv.isMasterClockGating(mid),
          "retain structural protection when only LINK_BUF installs");
    tv.setPropagatedClock(true);
    tv.updateIncremental();
    check(!tv.isClockPin(y, early) && !tv.predictCellArc(mid, "CK", "Y", 0, 20e-12f, early).valid,
          "incomplete early gate delay must be rejected");
    for (auto rf : {rise, RiseFall::kFall})
      nearNs(tv.pinArrival(y, early, rf), .070, "inherited D -> Y after incomplete gate");
    tv.setPropagatedClock(false);
    check(tv.attachFromCurrentIsta(), "restore late model");
  }
  check(tv.loadMinCornerLiberty({gate.string()}) && tv.isMasterClockGating(mid), "load early-only clock gate");
  tv.setPropagatedClock(true);
  tv.updateIncremental();
  const float early_clock = tv.pinArrival(endpoint, early, rise);
  check(!tv.isClockPin(y, late) && !tv.isClockPin(endpoint, late) && tv.isClockPin(y, early) &&
            tv.isClockPin(endpoint, early) && tv.isClockPin(y) && tv.isClockPin(endpoint),
        "gate and constrained output carry clock only in the early corner");
  check(tv.isClockNet(dv.pinNet(y)) && !tv.isClockNet(dv.pinNet(z)) && std::isfinite(early_clock) && early_clock > 0,
        "the active early clock reaches only the output with a CK arc");
  nearNs(tv.pinArrival(y, late, rise), 0.070, "late D -> Y includes the 50 ps input delay");
  nearNs(tv.pinSlack(endpoint, late, rise), 0.830, "late setup through early clock gate");
  const auto a = dv.findInstPin(dv.findInst("gate"), "A");
  tv.setNetRcTree({din, {dv.netDriverPin(din), d, a}, {0.0, 20e-15, 0.0}, {{0, 1, 1000.0, 0.0}, {0, 2, 0.0, 0.0}}});
  tv.updateIncremental();
  nearNs(tv.pinArrival(endpoint, late, rise), 0.090, "incremental D wire delay reaches y");
  nearNs(tv.pinSlack(endpoint, late, rise), 0.810, "incremental setup through early clock gate");
  tv.setNetRcTreeForCorner(late, {dv.pinNet(y), {y, endpoint}, {0.0, 20e-15}, {{0, 1, 1000.0, 0.0}}});
  tv.updateIncremental();
  auto checkLateViolations = [&] {
    const auto metrics = tv.globalMetrics();
    check(metrics.slew_violations && metrics.cap_violations && metrics.fanout_violations,
          "early-only gate must not suppress late data slew, capacitance or fanout violations");
  };
  checkLateViolations();
  tv.syncFromAuthoritativeSta();
  checkLateViolations();
  tv.markDirtyNet(dv.pinNet(y));
  tv.updateIncremental();
  checkLateViolations();
  const auto fanin = tv.pinFaninArcs(endpoint, late);
  check(fanin.size() == 1 && fanin.front().from_pin == y && fanin.front().delay_s > 1e-12f,
        "shared output net retains the late wire delay");
  const float arrival = tv.pinArrival(endpoint, late, rise);
  check(arrival > 91e-12f && tv.pinArrival(endpoint, early, rise) == early_clock,
        "late output RC changes only data timing");
  nearNs(tv.pinSlack(d, late, rise), 0.900 - arrival * 1e9, "shared output delay propagates back to D");
  {
    ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&dual, 1));
    tv.setPropagatedClock(false);
    scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
    check(!tv.isClockNet(dv.pinNet(y)) && !tv.isClockPin(endpoint) && tv.isClockPin(y, early) && !tv.isClockPin(y, late),
          "disabling propagation clears the output clock but preserves the static early gate role");
  }
  check(tv.isClockNet(dv.pinNet(y)) && tv.isClockPin(endpoint, early) && !tv.isClockPin(endpoint, late) &&
            tv.pinArrival(endpoint, late, rise) == arrival &&
            tv.pinArrival(endpoint, early, rise) == early_clock, "rollback restores clock and data corners");
  tv.setPropagatedClock(false);
  tv.detach();

  check(tv.attachFromCurrentIsta() && tv.loadMinCornerLiberty({partial.string()}) && tv.hasDualCorner(),
        "load partial min library with a valid Z delay and only transitions on Y");
  nearNs(tv.pinArrival(y, early, rise), 0.070, "transition-only Y inherits the early D -> Y delay");
  const auto inherited = tv.predictCellArc(mid, "D", "Y", 1e-15f, 20e-12f, early);
  check(inherited.valid && tv.predictCellArc(mid, "D", "Z", 1e-15f, 20e-12f, early).valid,
        "inherited Y and min Z delays are both active");
  nearNs(inherited.delay_s, 0.020, "inherited early Y delay");
  tv.detach();

  auto max_db = STADM.getDatabase(), min_db = max_db;
  check(max_db.liberty().get_cell_map().at("DUAL").get_port_map().erase("Z") == 1, "remove max Z port");
  min_db.graph().points()["din"].set_is_clock_point(true);
  min_db.graph().points()["y"].set_is_clock_point(true);
  check(tv.attachFromIsta(&max_db, nullptr, &min_db, nullptr), "attach min-only Z port");
  check(tv.isPinThreeState(z) && !tv.isPinThreeState(y) && !tv.isPinThreeState(d),
        "min-only Z is three-state while Y and D remain ordinary pins");
  const auto input = dv.netDriverPin(din);
  check(tv.isClockPin(input, early) && !tv.isClockPin(input, late) && tv.isStartpointPin(input) &&
            tv.isClockPin(endpoint, early) && !tv.isClockPin(endpoint, late) && tv.isEndpointPin(endpoint),
        "min graph clock points leave the late IO boundaries active");
  nearNs(tv.pinSlack(endpoint, late, rise), 0.830, "late setup between min graph clock points");
  check(!std::isfinite(tv.pinArrival(input, early, rise)) && !std::isfinite(tv.pinSlack(endpoint, early, rise)),
        "min graph clock points have no early IO data timing");
  tv.detach();
  STAI.destroySTA();

  check(dmInst->readLib({max.string(), partial.string()}) &&
            STAI.initSTA({{"-temp_directory_path", (work_dir / "partial_sta").string()},
                          {"-min_lib_paths", std::vector<std::string>{partial.string()}}}),
        "merge native min library with delays only on Z");
  auto check_fallback = [&] {
    nearNs(tv.pinArrival(y, early, rise), 0.070, "native early Y arrival with transition-only min arc");
    const auto arc = tv.predictCellArc(mid, "D", "Y", 1e-15f, 20e-12f, early);
    check(arc.valid && tv.predictCellArc(mid, "D", "Z", 1e-15f, 20e-12f, early).valid,
          "native min Z and inherited early Y are active");
    nearNs(arc.delay_s, 0.020, "native inherited early Y delay");
    tv.detach();
  };
  check(tv.attachFromCurrentIsta() && tv.hasDualCorner(), "attach native partial min library");
  check_fallback();

  // Older merged databases may still have a max-only Y and a transition-only min Y.
  auto merged = STADM.getDatabase();
  auto& arcs = merged.liberty().get_cell_map().at("DUAL").get_cell_arc_list();
  auto y_arc = std::find_if(arcs.begin(), arcs.end(), [](const auto& arc) { return arc.get_sink_port() == "Y"; });
  check(y_arc != arcs.end(), "missing native Y arc");
  y_arc->setAnalysisType(ista::AnalysisType::kMax);
  auto transitions = *y_arc;
  transitions.setAnalysisType(ista::AnalysisType::kMin);
  for (auto& lane : transitions.get_timing_arc_list()) lane.get_delay_table_map().clear();
  arcs.push_back(std::move(transitions));
  check(tv.attachFromIsta(&merged, nullptr), "attach pre-merged partial min library");
  check_fallback();
  STAI.destroySTA();
}

void checkLateClockEarlyCapture(const fs::path& work_dir, const fs::path& lef) {
  using namespace ieco::test;
  const auto def = work_dir / "capture.def", sdc = work_dir / "capture.sdc";
  const auto max = work_dir / "capture_max.lib", min = work_dir / "capture_min.lib";
  writeText(def, R"DEF(VERSION 5.8 ;
DESIGN capture ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 0 0 N DO 100 BY 1 STEP 200 0 ;
COMPONENTS 2 ;
  - dual DUAL + PLACED ( 1000 0 ) N ;
  - ff DFF_MIN_A + PLACED ( 3000 0 ) N ;
END COMPONENTS
PINS 2 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 1000 ) N ;
END PINS
NETS 4 ;
  - clk ( PIN clk ) ( dual CK ) ( ff CK ) + USE CLOCK ;
  - din ( PIN din ) ( dual D ) ( ff SE ) ;
  - y ( dual Y ) ( ff D ) ;
  - q ( ff Q ) ;
END NETS
END DESIGN
)DEF");
  writeText(sdc, kCheckCoverageSdc);
  auto model = [](bool gate) {
    std::string cell = "  cell (DUAL) {\n";
    if (gate) cell += "    clock_gating_integrated_cell : latch_posedge;\n";
    cell += R"LIB(    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (Y) { direction : output;
)LIB";
    cell += gate ? "      function : \"CK\";\n" : "      function : \"D\";\n";
    cell += checkTimingArc(gate ? "CK" : "D", "combinational") + "    }\n  }\n";
    return checkCoverageLib(gate ? "capture_max" : "capture_min", false, CheckCoverage::kBoth, 20, cell);
  };
  writeText(max, model(true));
  writeText(min, model(false));
  dmInst->reset();
  dmInst->init("");
  check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true) && dmInst->readDef(def.string()) &&
            dmInst->readLib({max.string()}), "load late clock driving FF/D");
  dmInst->get_config().set_sdc_path(sdc.string());
  check(STAI.initSTA({{"-temp_directory_path", (work_dir / "capture_sta").string()}}), "initialize late clock path");
  STAI.runSTA();
  check(STADM.getDatabase().graph().points().at("ff:D").get_is_clock_point(), "max graph clock reaches ff:D");
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attachFromCurrentIdm() && tv.attachFromCurrentIsta() && tv.loadMinCornerLiberty({min.string()}),
        "attach late clock and early data path");
  tv.setPropagatedClock(true);
  tv.updateIncremental();
  const auto ff_d = dv.findInstPin(dv.findInst("ff"), "D");
  const auto data = dv.findInstPin(dv.findInst("dual"), "D");
  check(tv.isClockPin(ff_d) && tv.isClockPin(ff_d, late) && !tv.isClockPin(ff_d, early) && tv.isEndpointPin(ff_d),
        "late clock point remains an early capture endpoint");
  const float arrival = tv.pinArrival(ff_d, early, rise);
  check(std::isfinite(arrival) && arrival > tv.pinArrival(data, early, rise) &&
            std::isfinite(tv.pinSlack(ff_d, early, rise)), "early D -> Y -> FF/D has hold timing");
  session.flushAllAndDetach();
  STAI.destroySTA();
}

void checkSameOutputCoverage(const fs::path& work_dir) {
  using namespace ieco::test;
  const auto lef = work_dir / "pair.lef", def = work_dir / "pair.def", sdc = work_dir / "pair.sdc";
  const auto max = work_dir / "pair_max.lib", min = work_dir / "pair_min.lib";
  writeText(lef, checkCoverageLef(R"LEF(MACRO PAIR
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END B
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Y
END PAIR
)LEF"));
  // Swap the input connections so each arc determines one early arrival.
  writeText(def, R"DEF(VERSION 5.8 ;
DESIGN pair ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 0 0 N DO 100 BY 1 STEP 200 0 ;
COMPONENTS 2 ;
  - via_a PAIR + PLACED ( 1000 0 ) N ;
  - via_b PAIR + PLACED ( 3000 0 ) N ;
END COMPONENTS
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 1000 ) N ;
  - slow + NET slow + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
END PINS
NETS 5 ;
  - clk ( PIN clk ) + USE CLOCK ;
  - din ( PIN din ) ( via_a A ) ( via_b B ) ;
  - slow ( PIN slow ) ( via_a B ) ( via_b A ) ;
  - ya ( via_a Y ) ;
  - yb ( via_b Y ) ;
END NETS
END DESIGN
)DEF");
  writeText(sdc, std::string(kCheckCoverageSdc) + "set_input_delay -clock clk 200 [get_ports slow]\n");
  auto model = [](bool early_corner) {
    std::string lib = kClassificationLib;
    lib.resize(lib.find("  bus_naming_style"));
    lib += R"LIB(  cell (PAIR) {
    pin (A) { direction : input; }
    pin (B) { direction : input; }
    pin (Y) { direction : output; function : "A & B";
)LIB";
    auto arc = [&](const std::string& source, int delay) {
      lib += "      timing () { related_pin : \"" + source + "\"; timing_type : combinational; timing_sense : positive_unate;\n";
      if (delay) {
        const std::string value = std::to_string(delay);
        const std::string row = "\"" + value + ", " + value + "\"";
        const std::string table = " (delay_lut) { values (" + row + ", " + row + "); }\n";
        lib += "        cell_rise" + table + "        cell_fall" + table;
      }
      lib += R"LIB(        rise_transition (delay_lut) { values ("10, 10", "10, 10"); }
        fall_transition (delay_lut) { values ("10, 10", "10, 10"); }
      }
)LIB";
    };
    arc("A", early_corner ? 10 : 40);
    arc("B", early_corner ? 0 : 30);
    return lib + "    }\n  }\n}\n";
  };
  writeText(max, model(false));
  writeText(min, model(true));
  dmInst->reset();
  dmInst->init("");
  check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true) && dmInst->readDef(def.string()),
        "load two-input timing fixture");
  dmInst->get_config().set_sdc_path(sdc.string());
  const auto temp = (work_dir / "pair_sta").string();
  check(dmInst->readLib({max.string()}) && STAI.initSTA({{"-temp_directory_path", temp}}), "initialize max PAIR");
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attachFromCurrentIdm(), "attach PAIR design");
  const auto ya = dv.findInstPin(dv.findInst("via_a"), "Y"), yb = dv.findInstPin(dv.findInst("via_b"), "Y");
  auto verify = [&] {
    check(tv.hasDualCorner(), "PAIR must have an early corner");
    nearNs(tv.pinArrival(ya, early, rise), 0.060, "A -> Y uses the 10 ps min delay");
    nearNs(tv.pinArrival(yb, early, rise), 0.080, "B -> Y inherits the 30 ps max delay");
    nearNs(tv.pinArrival(yb, late, rise), 0.240, "late A -> Y retains its 40 ps delay");
    tv.detach();
  };
  check(tv.attachFromCurrentIsta() && tv.loadMinCornerLiberty({min.string()}), "load separate PAIR min Liberty");
  verify();
  STAI.destroySTA();
  check(dmInst->readLib({max.string(), min.string()}) &&
            STAI.initSTA({{"-temp_directory_path", temp}, {"-min_lib_paths", std::vector<std::string>{min.string()}}}) &&
            tv.attachFromCurrentIsta(), "attach native merged PAIR Liberty");
  verify();
  // Older merged databases marked every late arc on a partially covered output max-only.
  auto merged = STADM.getDatabase();
  for (auto& arc : merged.liberty().get_cell_map().at("PAIR").get_cell_arc_list()) {
    if (arc.get_source_port() == "B") arc.setAnalysisType(ista::AnalysisType::kMax);
  }
  check(tv.attachFromIsta(&merged, nullptr), "attach older merged PAIR Liberty");
  verify();
  session.flushAllAndDetach();
  STAI.destroySTA();
}

void checkMultiOutputOverrides(const fs::path& work_dir, ieco::DesignView& dv, ieco::TimingView& tv) {
  using namespace ieco::test;
  const auto max = work_dir / "two_max.lib", min = work_dir / "two_min.lib";
  const auto temp = (work_dir / "two_sta").string();
  std::string header = kClassificationLib;
  header.resize(header.find("  bus_naming_style"));
  auto outputs = [&](const std::string& source, bool partial, bool checks = false) {
    std::string cell = "cell(DUAL){";
    if (partial) cell += "clock_gating_integrated_cell:latch_posedge;";
    for (const std::string pin : {"CK", "D", "VDD", "PAD"}) {
      cell += "pin(" + pin + "){direction:input;";
      if (pin == "CK") cell += "clock:true;";
      if (source == "D" && (pin == "D" || pin == "CK"))
        cell += "rise_capacitance:0.002; fall_capacitance:0.003;";
      // Keep the same sequential classification in both libraries. Only
      // the max model checks D, while min checks an unusable PG/INOUT pin.
      if (checks && pin == source)
        cell += R"(timing(){related_pin:"CK"; timing_type:hold_rising;
          rise_constraint(scalar){values("30");} fall_constraint(scalar){values("40");}})";
      cell += "}";
    }
    for (const std::string sink : {"Y", "Z"}) {
      cell += "pin(" + sink + "){direction:output; function:\"D\";";
      cell += checkTimingArc(source, "combinational", 20, !partial || sink == "Y") + "}";
    }
    return cell + "}\n";
  };
  const auto buffer = "cell(LINK_BUF){pin(A){direction:input;} pin(Y){direction:output; " +
                      checkTimingArc("A", "combinational") + "}}\n";
  writeText(max, header + outputs("D", false) + buffer + "}");
  writeText(min, header + outputs("CK", true) + "}");
  check(dmInst->readLib({max.string()}) && STAI.initSTA({{"-temp_directory_path", temp}}) &&
            tv.attachFromCurrentIsta(), "attach two-output data cell");
  const auto dual = dv.findInst("dual"), mid = dv.instMaster(dual);
  auto data = [&] {
    std::vector<float> values;
    for (const std::string sink : {"Y", "Z"}) {
      const auto pin = dv.findInstPin(dual, sink);
      check(!tv.isClockPin(pin, early) && !tv.predictCellArc(mid, "CK", sink, 0, 20e-12f, early).valid,
            "partial ICG installed CK -> " + sink);
      for (auto rf : {rise, RiseFall::kFall}) {
        const auto arrival = tv.pinArrival(pin, early, rf);
        check(std::isfinite(arrival) && arrival > 50e-12f, "missing D -> " + sink);
        values.push_back(arrival);
      }
    }
    return values;
  };
  const auto inherited = data();
  check(!tv.loadMinCornerLiberty({min.string()}) && !tv.hasDualCorner(), "partial ICG activated min timing");
  const auto mixed = work_dir / "two_mixed.lib";
  writeText(mixed, header + outputs("CK", true) + buffer + "}");
  check(tv.loadMinCornerLiberty({mixed.string()}) && tv.isMasterClockGating(mid), "missing structural ICG protection");
  tv.setPropagatedClock(true);
  tv.updateIncremental();
  check(data() == inherited, "partial ICG displaced inherited data");
  tv.setPropagatedClock(false);
  tv.detach();
  STAI.destroySTA();

  auto native = [&](const std::string& early_cell) {
    writeText(min, header + early_cell + "}");
    check(dmInst->readLib({max.string(), min.string()}) &&
              STAI.initSTA({{"-temp_directory_path", temp}, {"-min_lib_paths", std::vector<std::string>{min.string()}}}) &&
              tv.attachFromCurrentIsta(), "attach native two-output model");
  };
  for (bool checks : {false, true}) {
    writeText(max, header + outputs("D", false, checks) + buffer + "}");
    for (const std::string source : {"VDD", "PAD"}) {
      native(outputs(source, false, checks));
      const auto& cell = STADM.getDatabase().liberty().get_cell_map().at("DUAL");
      check(cell.get_has_min_corner() && !cell.get_port_map().at("D").get_has_min_capacitance(),
            "expected inherited input capacitance alongside min data");
      check(!tv.hasDualCorner() && data() == inherited, "unbound native " + source + " activated min timing");
      check(!tv.predictCellArc(mid, source, "Y", 0, 20e-12f, early).valid, "unbound native arc installed");
      tv.detach();
      STAI.destroySTA();
    }
  }

  auto ff = [&](bool is_min) {
    std::string cell = R"(cell(TWO_FF){ff(IQ,IQN){clocked_on:"CK"; next_state:"D";}
      pin(CK){direction:input; clock:true;} pin(D){direction:input;})";
    for (const std::string sink : {"Q", "QN"}) {
      cell += "pin(" + sink + "){direction:output; function:\"IQ\";";
      if (!is_min) cell += checkTimingArc("CK", "rising_edge");
      else if (sink == "Q") cell += checkTimingArc("D", "combinational");
      cell += "}";
    }
    return cell + "}";
  };
  ieco::EcoTransaction tx(dv);
  const auto inst = addRegister(dv, "two_ff", "TWO_FF", dv.findNet("clk"));
  check(dv.connectPin(dv.findInstPin(inst, "QN"), dv.createNet("two_ff_qn")), "wire QN");
  writeText(max, header + outputs("D", false) + buffer + ff(false) + "}");
  native(ff(true));
  check(!STADM.getDatabase().liberty().get_cell_map().at("TWO_FF").get_has_min_corner() && !tv.hasDualCorner(),
        "unusable native FF data activated min timing");
  for (const std::string sink : {"Q", "QN"}) {
    const auto pin = dv.findInstPin(inst, sink);
    for (auto rf : {rise, RiseFall::kFall})
      check(tv.isStartpointPin(pin) && std::isfinite(tv.pinArrival(pin, early, rf)) &&
                tv.pinArrival(pin, early, rf) == tv.pinArrival(pin, late, rf), "lost inherited CK -> " + sink);
  }
  tv.detach();
  tx.rollback();
  STAI.destroySTA();
}

void testCornerRoles(const fs::path& work_dir) {
  using namespace ieco::test;
  const auto lef = work_dir / "roles.lef", def = work_dir / "roles.def", sdc = work_dir / "roles.sdc";
  const auto max = work_dir / "roles_max.lib", min = work_dir / "roles_min.lib";
  writeText(lef, checkCoverageLef(R"LEF(MACRO DUAL
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END D
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Y
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Z
  PIN VDD DIRECTION INPUT ; USE POWER ; PORT LAYER M1 ; RECT 0.1 0.5 0.2 0.6 ; END END VDD
  PIN PAD DIRECTION INOUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.5 0.4 0.6 ; END END PAD
  PIN SE DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.5 0.6 0.6 ; END END SE
END DUAL
MACRO TWO_FF
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END D
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Q
  PIN QN DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END QN
END TWO_FF
)LEF"));
  writeText(def, R"DEF(VERSION 5.8 ;
DESIGN roles ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 0 0 N DO 100 BY 1 STEP 200 0 ;
COMPONENTS 2 ;
  - dual DUAL + PLACED ( 1000 0 ) N ;
  - gate LINK_BUF + PLACED ( 3000 0 ) N ;
END COMPONENTS
PINS 5 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 1000 ) N ;
  - y + NET y + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 0 ) N ;
  - z + NET z + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 1000 ) N ;
  - g + NET g + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 2000 ) N ;
END PINS
NETS 5 ;
  - clk ( PIN clk ) ( dual CK ) + USE CLOCK ;
  - din ( PIN din ) ( dual D ) ( gate A ) ;
  - y ( dual Y ) ( PIN y ) ;
  - z ( dual Z ) ( PIN z ) ;
  - g ( gate Y ) ( PIN g ) ;
END NETS
END DESIGN
)DEF");
  writeText(sdc, std::string(kCheckCoverageSdc) + "set_output_delay -clock clk 100 [get_ports {y z g}]\n");
  writeText(max, cornerRoleLib("roles_max", false, false));
  writeText(min, cornerRoleLib("roles_min", true, false));
  dmInst->reset();
  dmInst->init("");
  check(dmInst->readLef({(work_dir / "tech.lef").string(), lef.string()}, true) && dmInst->readDef(def.string()), "roles design");
  dmInst->get_config().set_sdc_path(sdc.string());
  const auto temp = (work_dir / "roles_sta").string();
  check(dmInst->readLib({max.string()}) && STAI.initSTA({{"-temp_directory_path", temp}}), "roles iSTA initialization");
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attachFromCurrentIdm() && tv.attachFromCurrentIsta(), "attach late roles");
  const auto dual = dv.findInst("dual"), gate = dv.findInst("gate");
  const auto d = dv.findInstPin(dual, "D"), y = dv.findInstPin(dual, "Y"), z = dv.findInstPin(dual, "Z");
  const auto a = dv.findInstPin(gate, "A"), g = dv.findInstPin(gate, "Y");
  const float launch = tv.pinArrival(y, late, rise), inherited = tv.pinArrival(z, early, rise);
  check(tv.loadMinCornerLiberty({min.string()}) && tv.hasDualCorner(), "attach partial early roles");
  check(tv.isStartpointPin(y) && launch > 0 && launch < 50e-12f && tv.pinArrival(y, late, rise) == launch,
        "late Y launches from rising CK");
  const float data = tv.pinArrival(y, early, rise), buffered = tv.pinArrival(g, late, rise);
  check(data > tv.pinArrival(d, early, rise) && std::isfinite(data) && std::isfinite(tv.pinSlack(y, early, rise)),
        "early D -> Y reaches the constrained output with hold slack");
  check(!tv.predictCellArc(dv.instMaster(dual), "CK", "Y", 1e-15f, 20e-12f, early).valid,
        "early Y no longer has a CK arc");
  check(std::isfinite(inherited) && inherited > tv.pinArrival(d, early, rise) && tv.pinArrival(z, early, rise) == inherited &&
            std::isfinite(tv.pinSlack(z, early, rise)), "unmodeled Z retains its inherited early D arc");
  const auto mid = dv.instMaster(gate);
  check(tv.isMasterClockGating(mid) && tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid},
        "min-only ICG is protected from resizing");
  const auto fanin = tv.pinFaninArcs(g);
  check(fanin.size() == 1 && fanin.front().is_combinational && buffered > tv.pinArrival(a, late, rise) &&
            std::isfinite(buffered) && std::isfinite(tv.pinSlack(g, late, rise)), "late gate A -> Y retains setup timing");
  const auto din = dv.findNet("din");
  tv.setNetRcTree({din, {dv.netDriverPin(din), d, a}, {0.0, 20e-15, 20e-15}, {{0, 1, 1000.0, 0.0}, {0, 2, 1000.0, 0.0}}});
  tv.updateIncremental();
  check(tv.pinArrival(y, late, rise) == launch && tv.pinArrival(y, early, rise) > data + 10e-12f &&
            tv.pinArrival(z, early, rise) > inherited + 10e-12f && tv.pinArrival(g, late, rise) > buffered + 10e-12f,
        "incremental input RC reaches only active data paths");
  tv.detach();
  STAI.destroySTA();

  checkMixedOutputCorners(work_dir, dv, tv);
  checkMultiOutputOverrides(work_dir, dv, tv);

  // Native iSTA merges the libraries before iECO sees them. Z has no enable/disable arc.
  const auto native_max = work_dir / "native_max.lib", native_min = work_dir / "native_min.lib";
  writeText(native_max, cornerRoleLib("native_max", false, true));
  writeText(native_min, cornerRoleLib("native_min", false, true));
  auto init_native = [&](const fs::path& late_path) {
    check(dmInst->readLib({late_path.string(), native_min.string()}), "read native corner pair");
    return STAI.initSTA({{"-temp_directory_path", temp}, {"-min_lib_paths", std::vector<std::string>{native_min.string()}}});
  };
  check(init_native(native_max) && tv.attachFromCurrentIsta() && tv.hasDualCorner(), "attach native iSTA min/max models");
  check(tv.isPinThreeState(z) && !tv.isPinThreeState(y), "native merge preserves expression-only three-state on Z");
  session.flushAllAndDetach();
  STAI.destroySTA();
  for (bool arc_only : {false, true}) {
    if (arc_only) writeText(native_min, cornerRoleLib("native_min_arc", false, false, true));
    bool rejected = false;
    try {
      init_native(max);
    } catch (const std::invalid_argument& error) {
      rejected = std::string(error.what()).find("Incompatible min/max Liberty models for cell 'DUAL'") != std::string::npos;
    }
    STAI.destroySTA();
    check(rejected, arc_only ? "native iSTA must reject a tableless min-only three-state arc"
                             : "native iSTA must reject a min-only three-state expression");
  }
  checkLateClockEarlyCapture(work_dir, lef);
  checkSameOutputCoverage(work_dir);
}

void checkDirectAsymmetricCorners(ieco::DesignView& dv, ieco::TimingView& tv) {
  auto min_db = STADM.getDatabase();
  auto& cells = min_db.liberty().get_cell_map();
  for (const auto* name : {"ASYM_REG_X1", "ASYM_REG_X2"}) {
    auto& cell = cells.at(name);
    cell.get_port_map().at("Y").set_function_expression({});
    auto& arc = cell.get_cell_arc_list().at(0);
    arc.set_is_clock_arc(true);
    for (auto& lane : arc.get_timing_arc_list()) lane.set_trigger_trans_type(ista::TransType::kRise);
  }
  for (const auto* name : {"OPAQUE_MIN_FF_X1", "OPAQUE_MIN_FF_X2"}) {
    cells.at(name).get_sequential_groups().clear();
    cells.at(name).get_port_map().at("Q").set_function_expression({});
  }
  // Even matching ff declarations cannot establish polarity without a Q function.
  for (const auto* name : {"DFF_SIGCLK", "DFF_CLK"}) cells.at(name).get_port_map().at("Q").set_function_expression({});
  check(tv.attachFromIsta(&STADM.getDatabase(), nullptr, &min_db, nullptr), "attach asymmetric iSTA databases");
  ieco::test::checkAsymmetricCorners(dv, tv, check);
  ieco::test::checkSequentialPair(dv, tv, check, "DFF_SIGCLK", "DFF_CLK", false);

  const auto inst = dv.findInst("u_asym");
  const auto a = dv.findInstPin(inst, "A"), y = dv.findInstPin(inst, "Y");
  const auto din = dv.findNet("din");
  const float launch = tv.pinArrival(y, early, rise), arrival = tv.pinArrival(y, late, rise);
  check(tv.isStartpointPin(y) && std::isfinite(launch), "asymmetric Y launches in the early corner");
  tv.setNetRcTreeForCorner(late, {din, {dv.netDriverPin(din), a}, {0.0, 20e-15}, {{0, 1, 1000.0, 0.0}}});
  tv.updateIncremental();
  check(tv.pinArrival(y, late, rise) > arrival + 10e-12f && tv.pinArrival(y, early, rise) == launch,
        "late input RC updates asymmetric Y without changing its early launch");
  ieco::test::checkAsymmetricCorners(dv, tv, check);
  tv.detach();

  auto max_db = STADM.getDatabase();
  for (const auto* name : {"DUAL_TS_Z", "EXPR_ONLY", "BUS_ARC_ONLY", "CORE_MACRO", "ICG_POS"})
    check(max_db.liberty().get_cell_map().erase(name) == 1, std::string("remove entire max model for ") + name);
  check(tv.attachFromIsta(&max_db, nullptr, &min_db, nullptr), "attach min-only masters");
  const auto dual = dv.findInst("u_dual_z"), mid = dv.instMaster(dual);
  check(tv.isMasterThreeState(mid) && tv.isPinThreeState(dv.findInstPin(dual, "Z")) &&
            !tv.isPinThreeState(dv.findInstPin(dual, "Y")) && !tv.isPinThreeState(dv.findInstPin(dual, "EN")),
        "min-only master retains three-state protection only on Z");
  check(!tv.isMasterBuffer(mid) && !tv.isMasterInverter(mid) && tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid},
        "min-only master cannot be resized");
  check(tv.isPinThreeState(dv.findInstPin(dv.findInst("u_expr"), "Q")) &&
            tv.isPinThreeState(dv.findInstPin(dv.findInst("u_bus_arc"), "DATA[0]")),
        "min-only expression and bus arc retain pin protection");
  const auto macro = dv.findMaster("CORE_MACRO");
  check(tv.isMasterMacro(macro) && tv.isMasterSequential(macro) && dv.isInstSequential(dv.findInst("u_macro")) &&
            tv.isMasterClockGating(dv.findMaster("ICG_POS")) && !dv.isInstSequential(dv.findInst("u_icg")),
        "min-only macro and gate retain safety flags and sequential overrides");
  tv.detach();
}

void testPinThreeStateAndSequentialSync(const fs::path& work_dir) {
  const auto cells = work_dir / "classification.lef";
  const auto def = work_dir / "classification.def";
  const auto lib = work_dir / "classification.lib";
  const auto sdc = work_dir / "classification.sdc";
  writeText(cells, ieco::test::classificationLef());
  writeText(def, ieco::test::kClassificationDef);
  writeText(lib, ieco::test::classificationLib());
  writeText(sdc, ieco::test::kClassificationSdc);
  dmInst->reset();
  dmInst->init("");
  check(dmInst->readLef({(work_dir / "tech.lef").string(), cells.string()}, true), "classification LEF");
  check(dmInst->readDef(def.string()), "classification DEF");
  dmInst->readLib({lib.string()});
  dmInst->get_config().set_sdc_path(sdc.string());
  check(STAI.initSTA({{"-temp_directory_path", (work_dir / "classification_sta").string()}}),
        "classification iSTA initialization");

  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attachFromCurrentIdm(), "classification design attachment");
  ieco::test::checkLefClassification(dv, tv, check);
  checkSequentialOverridePriority(dv);
  ieco::test::checkLefClassification(dv, tv, check);
  checkSequentialOverrideReattach(dv, tv);
  checkDirectAsymmetricCorners(dv, tv);
  check(tv.attachFromCurrentIsta(), "classification iSTA attachment");
  ieco::test::checkLibertyClassification(dv, tv, check);
  ieco::test::checkMixedTimingRegister(dv, tv, check);
  {
    const auto inst = dv.findInst("u_mixed");
    const auto a = dv.findInstPin(inst, "A"), y = dv.findInstPin(inst, "Y"), q = dv.findInstPin(inst, "Q");
    const auto din = dv.findNet("din");
    const float launch = tv.pinArrival(q, late, rise), arrival = tv.pinArrival(y, late, rise);
    tv.setNetRcTree({din, {dv.netDriverPin(din), a}, {0.0, 20e-15}, {{0, 1, 1000.0, 0.0}}});
    tv.updateIncremental();
    check(tv.pinArrival(y, late, rise) > arrival + 10e-12f && tv.pinArrival(q, late, rise) == launch,
          "incremental input delay reaches mixed Y and leaves Q unchanged");
    ieco::test::checkMixedTimingRegister(dv, tv, check);
  }
  const auto min_lib = work_dir / "classification_min.lib";
  writeText(min_lib, ieco::test::classificationLib("classification_min", /*asymmetric_min=*/true));
  check(tv.loadMinCornerLiberty({min_lib.string()}), "load asymmetric iSTA corners");
  ieco::test::checkAsymmetricCorners(dv, tv, check);
  ieco::test::checkMixedTimingRegister(dv, tv, check);
  {
    ieco::TimingView secondary_tv(dv, session.eventBus());
    check(secondary_tv.attachFromCurrentIsta(), "secondary iSTA attachment");
    ieco::test::checkLibertyClassification(dv, tv, check);
    ieco::test::checkLibertyClassification(dv, secondary_tv, check);
  }
  ieco::test::checkSurvivingTimingView(dv, tv, check);
  tv.detach();
  ieco::test::checkLefClassification(dv, tv, check);

  {
    ieco::TimingView tv_b(dv, session.eventBus());
    check(tv.attachFromCurrentIsta() && tv_b.attachFromCurrentIsta(), "attach both iSTA views");
    tv.detach();
    ieco::test::checkSurvivingTimingView(dv, tv_b, check);
    tv_b.detach();
    ieco::test::checkLefClassification(dv, tv_b, check);
  }

  check(tv.attachFromCurrentIsta(), "reattach iSTA for classification edits");
  ieco::test::checkResizeEquivalence(dv, tv, check);
  check(!tv.isEndpointPin(dv.findInstPin(dv.findInst("u_ff_nochk"), "D")), "unchecked FF has no iSTA capture boundary");
  ieco::test::checkResizeEndpoints(dv, tv, check);
  checkClockGateAndLatchSlew(dv, tv);
  check(dv.resyncFromIdb(), "classification iDB resync");
  ieco::test::checkLibertyClassification(dv, tv, check);
  ieco::test::checkClassificationEdits(dv, tv, check);

  // iSTA rejects missing signal cells during import. Remove the two models
  // from a copy of the loaded database and reattach without detaching first.
  auto partial = STADM.getDatabase();
  check(partial.liberty().get_cell_map().erase("DFF_SIGCLK") == 1, "remove DFF_SIGCLK model");
  check(partial.liberty().get_cell_map().erase("DFF_CLK") == 1, "remove DFF_CLK model");
  check(tv.attachFromIsta(&partial, nullptr), "reattach partial iSTA library");
  ieco::test::checkMissingMaster(dv, tv, check);
  if (ieco::TimingView::isOpenStaAvailable()) {
    ieco::OpenStaAttachConfig cfg;
    cfg.max_lib_paths = {lib.string()};
    cfg.sdc_path = sdc.string();
    {
      ieco::TimingView secondary_tv(dv, session.eventBus());
      check(secondary_tv.attachFromOpenSta(cfg), "OpenSTA fills missing iSTA master models");
      ieco::test::checkLibertyClassification(dv, secondary_tv, check);
    }
    ieco::test::checkMissingMaster(dv, tv, check);
    check(tv.attachFromOpenSta(cfg), "switch from partial iSTA to complete OpenSTA library");
    ieco::test::checkLibertyClassification(dv, tv, check);
    check(tv.attachFromIsta(&partial, nullptr), "switch from OpenSTA to partial iSTA library");
    ieco::test::checkMissingMaster(dv, tv, check);
  }
  check(tv.attachFromCurrentIsta(), "restore complete iSTA library");
  ieco::test::checkLibertyClassification(dv, tv, check);
  tv.detach();
  ieco::test::checkDetachedEdits(dv, tv, check);
  session.flushAllAndDetach();
  STAI.destroySTA();
}

}  // namespace

int main() {
  const fs::path work_dir =
      fs::temp_directory_path() / ("ecc_ieco_ista_inc_" + std::to_string(getpid()));
  fs::create_directories(work_dir);

  try {
    const fs::path tech_lef = work_dir / "tech.lef";
    const fs::path cell_lef = work_dir / "cells.lef";
    const fs::path max_lib = work_dir / "typ.lib";
    const fs::path min_lib = work_dir / "min.lib";
    const fs::path def_path = work_dir / "design.def";
    const fs::path sdc_path = work_dir / "design.sdc";
    writeText(tech_lef, kTechLef);
    writeText(cell_lef, kCellLef);
    writeText(max_lib, makeLiberty("typ_lib", 0.70, 25.0, 1.0));
    auto min_text = makeLiberty("min_lib", 0.77, 0.0, 0.55);
    const std::string ck_cap = "rise_capacitance : 0.006";
    min_text.replace(min_text.find(ck_cap), ck_cap.size(), "rise_capacitance : 0.009");
    writeText(min_lib, min_text);
    writeText(def_path, kDef);
    writeText(sdc_path, kSdc);

    dmInst->init("");
    dmInst->readLef({tech_lef.string(), cell_lef.string()}, true);
    dmInst->readDef(def_path.string());
    dmInst->readLib({max_lib.string()});
    dmInst->get_config().set_sdc_path(sdc_path.string());

    std::map<std::string, std::any> sta_cfg;
    sta_cfg["-temp_directory_path"] = (work_dir / "sta_work").string();
    check(STAI.initSTA(sta_cfg), "STAI.initSTA failed");
    STAI.runSTA();

    // Capture authoritative iSTA arrival at u_ff2:D for < 2% cross-check
    const auto& auth_pts = STADM.getDatabase().graph().points();
    auto auth_it = auth_pts.find("u_ff2:D");
    check(auth_it != auth_pts.end(), "authoritative u_ff2:D missing in iSTA");
    const double auth_arr_s = auth_it->second.get_arrival() * 1e-9;

    // Attach iECO DesignView + TimingView (dual-corner cross-PVT!)
    ieco::EcoSession session;
    auto& dv = session.design();
    auto& tv = session.timing();
    check(dv.attachFromCurrentIdm(), "attachFromCurrentIdm failed");
    check(tv.attachFromCurrentIsta(), "attachFromCurrentIsta failed");
    check(!tv.hasDualCorner(), "rise/fall capacitances must not activate a second corner");
    const auto ck = dv.findInstPin(dv.findInst("u_ff1"), "CK");
    check(std::abs(tv.pinInputCap(ck, early, rise) - 6e-15f) < 1e-18f, "single SS CK cap");
    const auto unrelated = work_dir / "unrelated.lib";
    writeText(unrelated, R"LIB(library (other) {
      time_unit : "1ps"; capacitive_load_unit (1, pf);
      cell (UNUSED) { pin (A) { direction : input; capacitance : 0.001; } }
    })LIB");
    const auto no_timing = work_dir / "no_timing.lib";
    writeText(no_timing, R"LIB(library (no_timing) {
      time_unit : "1ps"; capacitive_load_unit (1, pf);
      cell (BUFX1) {
        pin (A) { direction : input; capacitance : 0.001; }
        pin (Y) { direction : output; function : "A"; }
      }
    })LIB");
    const auto trans_only = work_dir / "trans_only.lib";
    writeText(trans_only, R"LIB(library (trans_only) {
      delay_model : table_lookup;
      time_unit : "1ps"; capacitive_load_unit (1, pf);
      lu_table_template (lut_2x2) {
        variable_1 : input_net_transition;
        variable_2 : total_output_net_capacitance;
        index_1 ("10.0, 100.0");
        index_2 ("0.005, 0.050");
      }
      cell (BUFX1) {
        pin (A) { direction : input; capacitance : 0.001; }
        pin (Y) { direction : output; function : "A";
          timing () { related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
            rise_transition (lut_2x2) { values ("10.0, 20.0", "15.0, 30.0"); }
            fall_transition (lut_2x2) { values ("10.0, 20.0", "15.0, 30.0"); }
          }
        }
      }
    })LIB");
    const auto rise_only_min = work_dir / "rise_only_min.lib";
    writeText(rise_only_min, R"LIB(library (rise_only_min) {
      delay_model : table_lookup; time_unit : "1ps"; capacitive_load_unit (1, pf);
      cell (BUFX1) {
        pin (A) { direction : input; }
        pin (Y) { direction : output; function : "A";
          timing () { related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
            cell_rise (scalar) { values ("90"); }
          }
        }
      }
    })LIB");
    const auto bad_hold = work_dir / "invalid_hold.lib";
    writeText(bad_hold, R"LIB(library(invalid_hold) {
      delay_model:table_lookup; time_unit:"1ps"; capacitive_load_unit(1,pf);
      cell(DFFX1) { pin(CK){direction:input; clock:true;}
        pin(B){direction:input; timing(){related_pin:"CK"; timing_type:hold_rising;
          rise_constraint(scalar){values("30");} fall_constraint(scalar){values("35");}}}}
    })LIB");
    check(!tv.loadMinCornerLiberty({bad_hold.string()}) && !tv.hasDualCorner(),
          "hold on missing data port must not enable min timing");
    for (const std::string source : {"B", "Y"}) {
      const auto invalid = work_dir / ("unbound_" + source + ".lib");
      const std::string sink = source == "B" ? "Y" : "A";
      writeText(invalid, "library(unbound_" + source + R"LIB() {
        delay_model:table_lookup; time_unit:"1ps"; capacitive_load_unit(1,pf);
        cell(BUFX1) { pin()LIB" + source + "){direction:input;} pin(" + sink +
                           R"LIB(){direction:output; timing(){related_pin:")LIB" + source + R"LIB("; timing_type:combinational;
          cell_rise(scalar){values("10");} cell_fall(scalar){values("15");} } } }
      })LIB");
      check(!tv.loadMinCornerLiberty({invalid.string()}) && !tv.hasDualCorner(),
            "unbound " + source + " -> " + sink + " must not enable min timing");
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
      check(!tv.loadMinCornerLiberty({rise_only_min.string()}) && !tv.hasDualCorner(),
            "incomplete rise-only override must be rejected on fresh and cached loads");
      check(!tv.loadMinCornerLiberty({unrelated.string()}) && !tv.hasDualCorner(),
            "unmatched MIN library including cache hit must be rejected");
      check(!tv.loadMinCornerLiberty({no_timing.string()}) && !tv.hasDualCorner(),
            "matching MIN library without early arcs or hold checks must be rejected");
      check(!tv.loadMinCornerLiberty({trans_only.string()}) && !tv.hasDualCorner(),
            "transition-only MIN library without delay tables must be rejected");
    }
    const auto partial_setup_only_min = work_dir / "partial_setup_only_min.lib";
    writeText(partial_setup_only_min, R"LIB(library (partial_setup_only_min) {
      delay_model : table_lookup;
      time_unit : "1ps"; capacitive_load_unit (1, pf);
      lu_table_template (lut_2x2) {
        variable_1 : input_net_transition;
        variable_2 : total_output_net_capacitance;
        index_1 ("10.0, 100.0");
        index_2 ("0.005, 0.050");
      }
      lu_table_template (chk_2x2) {
        variable_1 : related_pin_transition;
        variable_2 : constrained_pin_transition;
        index_1 ("10.0, 100.0");
        index_2 ("10.0, 100.0");
      }
      cell (BUFX1) {
        pin (A) { direction : input; capacitance : 0.001; }
        pin (Y) { direction : output; function : "A";
          timing () { related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
            cell_rise (lut_2x2) { values ("20.0, 40.0", "25.0, 50.0"); }
            cell_fall (lut_2x2) { values ("20.0, 40.0", "25.0, 50.0"); }
            rise_transition (lut_2x2) { values ("10.0, 20.0", "15.0, 30.0"); }
            fall_transition (lut_2x2) { values ("10.0, 20.0", "15.0, 30.0"); }
          }
        }
      }
      cell (DFFX1) {
        pin (CK) { direction : input; clock : true; capacitance : 0.006; }
        pin (D) { direction : input; capacitance : 0.003;
          timing () { related_pin : "CK"; timing_type : setup_rising;
            rise_constraint (chk_2x2) { values ("15.0, 20.0", "20.0, 25.0"); }
            fall_constraint (chk_2x2) { values ("15.0, 20.0", "20.0, 25.0"); }
          }
        }
        pin (Q) { direction : output; }
      }
    })LIB");
    check(tv.loadMinCornerLiberty({partial_setup_only_min.string()}) && tv.hasDualCorner(),
          "partial MIN library with usable early delay arcs must load");
    {
      const ieco::PinId ff2_d_partial = dv.findInstPin(dv.findInst("u_ff2"), "D");
      const auto early_eps = tv.measuredEndpointPins().hold;
      check(std::find(early_eps.begin(), early_eps.end(), ff2_d_partial) != early_eps.end(),
            "partial MIN library lacking hold check on DFFX1 must preserve MAX hold endpoint");
      const auto partial_m = tv.globalMetricsDetailed();
      check(partial_m.measured_hold_endpoints > 0 && std::isfinite(partial_m.raw_hold_wns),
            "partial MIN library lacking hold check on DFFX1 must keep measured hold WNS via MAX fallback");
    }
    check(tv.loadMinCornerLiberty({min_lib.string()}), "loadMinCornerLiberty failed");
    check(tv.hasDualCorner(), "expected dual-corner active");
    check(std::abs(tv.pinInputCap(ck, early, rise) - 9e-15f) < 1e-18f &&
              std::abs(tv.pinInputCap(ck, late, rise) - 6e-15f) < 1e-18f, "independent MIN and MAX CK caps");

    // 1. Cross-check zero-wire arrival vs authoritative iSTA (< 2% tolerance!)
    const ieco::PinId ff2_d = dv.findInstPin(dv.findInst("u_ff2"), "D");
    const float inc_arr_late = std::max(tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise),
                                        tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kFall));
    const double rel_err = std::abs(double(inc_arr_late) - auth_arr_s) / std::max(1e-12, std::abs(auth_arr_s));
    std::cout << "iSTA auth arr=" << (auth_arr_s * 1e12) << " ps, ista_inc arr=" << (inc_arr_late * 1e12)
              << " ps, rel_err=" << (rel_err * 100.0) << "%\n";
    check(rel_err < 0.02, "ista_inc arrival deviates > 2% from authoritative iSTA");

    // 2. Verify dual-corner min/early arrival is strictly faster (~0.55x) than max/late!
    const float inc_arr_early = std::min(tv.pinArrival(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise),
                                         tv.pinArrival(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kFall));
    check(inc_arr_early > 0.0f && inc_arr_early < 0.75f * inc_arr_late,
          "min-corner early arrival must be significantly faster than max-corner");

    // 3. Verify EquivCellIndex, cmosSeriesStackDepth, buffer/inverter classification & leakage!
    const ieco::MasterId m_b1 = dv.findMaster("BUFX1");
    const ieco::MasterId m_b2 = dv.findMaster("BUFX2");
    const ieco::MasterId m_inv = dv.findMaster("INVX1");
    const ieco::MasterId m_n3 = dv.findMaster("NAND3X1");
    const auto eq_buf = tv.equivMasters(m_b1);
    check(eq_buf.size() == 2, "BUFX1 and BUFX2 must form 2-cell equivalence group");
    check(tv.isMasterBuffer(m_b1) && tv.isMasterBuffer(m_b2) && !tv.isMasterBuffer(m_inv),
          "buffer classification mismatch");
    check(tv.isMasterInverter(m_inv) && !tv.isMasterInverter(m_b1), "inverter classification mismatch");
    check(tv.cmosSeriesStackDepth(m_inv) == 1 && tv.cmosSeriesStackDepth(m_n3) == 3,
          "cmosSeriesStackDepth mismatch");
    check(tv.cellLeakagePowerW(m_b2) > tv.cellLeakagePowerW(m_b1), "leakage power ordering mismatch");

    // 4. Verify Elmore RC + DMP-Ceff injection
    const ieco::NetId n2 = dv.findNet("n2");
    const ieco::PinId b1_y = dv.findInstPin(dv.findInst("u_b1"), "Y");
    const ieco::PinId inv1_a = dv.findInstPin(dv.findInst("u_inv1"), "A");
    ieco::NetRcTree rc;
    rc.net = n2;
    rc.node_pins = {b1_y, ieco::kInvalidId, inv1_a};
    rc.node_cap_f = {0.0, 5e-15, 0.0};
    rc.segments = {{0, 1, 200.0, 10e-15}, {1, 2, 300.0, 10e-15}};
    tv.setNetRcTree(rc);
    tv.updateIncremental();
    const float elm = tv.elmoreDelay(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    // Exact Elmore: R01*(5f+5f+5f+5f+3f) + R12*(5f+3f) = 200*23f + 300*8f = 7.0 ps!
    check(std::abs(elm - 7.0e-12f) < 0.2e-12f, "Elmore delay analytical check failed");
    const float arr_with_rc = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    check(arr_with_rc > inc_arr_late, "RC tree must increase downstream arrival");

    // 4b. Verify DesignView::routingLayers() + extractNetRcFromSegments()
    const auto& rlayers = dv.routingLayers();
    check(rlayers.size() == 2, "expected 2 LEF routing layers (M1, M2)");
    check(rlayers[0].res_ohm_per_m > 4.9e6 && rlayers[0].res_ohm_per_m < 5.1e6,
          "M1 LEF res_ohm_per_m expected ~5.0e6 Ohm/m");
    check(rlayers[0].cap_f_per_m > 1.1e-10 && rlayers[0].cap_f_per_m < 1.3e-10,
          "M1 LEF cap_f_per_m expected ~1.2e-10 F/m");
    ieco::RouteTree3D rt;
    rt.net = n2;
    const auto p_drv = dv.pinLocation(b1_y);
    const auto p_snk = dv.pinLocation(inv1_a);
    rt.segments.push_back({p_drv.x, p_drv.y, 0, p_snk.x, p_drv.y, 0});
    rt.segments.push_back({p_snk.x, p_drv.y, 0, p_snk.x, p_drv.y, 1});
    rt.segments.push_back({p_snk.x, p_drv.y, 1, p_snk.x, p_snk.y, 1});
    const ieco::NetRcTree ext_rc = ieco::extractNetRcFromSegments(dv, rt);
    check(ext_rc.net == n2 && !ext_rc.segments.empty(), "extractNetRcFromSegments failed");
    tv.setNetRcTree(ext_rc);
    tv.updateIncremental();
    check(tv.elmoreDelay(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise) > 0.0f,
          "extracted 3D segment RC tree must yield positive Elmore delay");
    // Restore previous explicit analytical RC tree for subsequent checks
    tv.setNetRcTree(rc);
    tv.updateIncremental();

    // 5. Verify UsefulSkew clock latency offset shifts endpoint slack
    const auto m_before_skew = tv.globalMetrics();
    const ieco::PinId ff2_ck = dv.findInstPin(dv.findInst("u_ff2"), "CK");
    tv.setClockLatencyOffset(ff2_ck, 20e-12f);  // +20 ps capture clock delay -> +20 ps setup slack
    tv.updateIncremental();
    const auto m_after_skew = tv.globalMetrics();
    check(m_after_skew.setup_wns > m_before_skew.setup_wns + 15e-12f,
          "positive capture clock latency offset must improve setup WNS");
    tv.clearClockLatencyOffsets();
    tv.updateIncremental();

    // 6. Verify 1,000 randomized ECO + FrozenConeSandbox (TrialScope) + Rollback:
    //    - Trial evaluation < 0.4 ms
    //    - Zero timing drift (< 1e-4 ns = 1e-13 s) after 1,000 trials!
    const auto base_metrics = tv.globalMetrics();
    const float base_d_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    const ieco::InstId u_b1 = dv.findInst("u_b1");
    const ieco::InstId u_b2 = dv.findInst("u_b2");

    // The forward wave reaches beyond the frozen cone. Every touched lane
    // and DRV set must return to the exact pre-trial state.
    const auto before_full = tv.globalMetricsDetailed();
    const auto before_path = tv.pinWorstPathTiming(ff2_d, late);
    const float before_cap = tv.netTotalCap(n2, late);
    {
      ieco::EcoTransaction tx(dv);
      ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
      check(dv.replaceMaster(u_b1, m_b2), "full resize");
      const auto improved = scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
      check(improved.valid && improved.complete_requireds && improved.complete_drv &&
                improved.metrics.setup_wns > before_full.metrics.setup_wns,
            "full trial must improve negative WNS");
      auto overloaded = rc;
      overloaded.node_cap_f[1] = 500e-15;
      tv.setNetRcTree(overloaded);
      const auto worse = scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
      check(worse.metrics.cap_violations > before_full.metrics.cap_violations &&
                worse.raw_setup_wns < before_full.raw_setup_wns, "trial RC and DRV coverage");
      tx.rollback();
    }
    const auto after_full = tv.globalMetricsDetailed();
    const auto after_path = tv.pinWorstPathTiming(ff2_d, late);
    check(before_full.raw_setup_wns == after_full.raw_setup_wns && before_full.raw_hold_wns == after_full.raw_hold_wns &&
              before_path.arrival_s == after_path.arrival_s && before_path.required_s == after_path.required_s &&
              before_cap == tv.netTotalCap(n2, late) && before_full.metrics.cap_violations == after_full.metrics.cap_violations &&
              before_full.metrics.slew_violations == after_full.metrics.slew_violations,
          "full trial must restore pin, net, DRV and raw metrics");
    tv.rebuildAllDrvSets();
    check(tv.globalMetrics().cap_violations == before_full.metrics.cap_violations &&
              tv.globalMetrics().slew_violations == before_full.metrics.slew_violations, "DRV rebuild parity");

    double total_trial_us = 0.0;
    constexpr int kTrials = 1000;
    for (int t = 0; t < kTrials; ++t) {
      const ieco::InstId seed = (t % 2 == 0) ? u_b1 : u_b2;
      const auto t0 = std::chrono::steady_clock::now();
      {
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&seed, 1));
        check(dv.replaceMaster(seed, m_b2), "trial replaceMaster failed");
        const auto trial_m = scope.evaluateTrial();
        // Upsizing BUFX1->BUFX2 on critical path should improve (or not regress) setup WNS
        check(trial_m.setup_wns >= base_metrics.setup_wns - 1e-13f,
              "upsizing trial WNS unexpectedly regressed");
        tx.rollback();
      }
      const auto t1 = std::chrono::steady_clock::now();
      total_trial_us += std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
    const double avg_trial_ms = (total_trial_us / kTrials) / 1000.0;
    const auto after_metrics = tv.globalMetrics();
    const float after_d_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    const double drift_ns = std::abs(double(after_d_arr) - double(base_d_arr)) * 1e9;
    std::cout << "1,000 FrozenConeSandbox trials: avg=" << avg_trial_ms
              << " ms/trial, drift=" << drift_ns << " ns\n";
    check(avg_trial_ms < 0.4, "FrozenConeSandbox exceeded 0.4 ms budget");
    check(drift_ns < 1e-4, "post-1000-trial drift exceeded 1e-4 ns");
    check(std::abs(after_metrics.setup_wns - base_metrics.setup_wns) < 1e-13f,
          "setup_wns drifted after 1,000 trials");

    // 7. Verify findPathEnds returns sorted paths with valid pin chain
    const auto ends = tv.findPathEnds(ieco::CornerMode::kLate, 5);
    check(!ends.empty() && !ends[0].path_pins.empty(), "findPathEnds returned empty");

    // 8. Verify real iSTA DmpCeffCalculator resistive shielding vs lumped total cap
    {
      ieco::NetRcTree lumped;
      lumped.net = n2;
      lumped.node_pins = {b1_y, ieco::kInvalidId, inv1_a};
      lumped.node_cap_f = {0.0, 20e-15, 20e-15};
      lumped.segments = {{0, 1, 0.0, 0.0}, {1, 2, 0.0, 0.0}};
      tv.setNetRcTree(lumped);
      tv.updateIncremental();
      const float drv_arr_lumped = tv.pinArrival(b1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise);

      ieco::NetRcTree resistive = lumped;
      resistive.segments = {{0, 1, 1500.0, 0.0}, {1, 2, 1500.0, 0.0}};
      tv.setNetRcTree(resistive);
      tv.updateIncremental();
      const float drv_arr_res = tv.pinArrival(b1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float snk_slew_res = tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float drv_slew_res = tv.pinSlew(b1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      std::cout << "DMP shielding: lumped drv_arr=" << (drv_arr_lumped * 1e12)
                << " ps, resistive drv_arr=" << (drv_arr_res * 1e12)
                << " ps, drv_slew=" << (drv_slew_res * 1e12)
                << " ps, snk_slew=" << (snk_slew_res * 1e12) << " ps\n";
      check(drv_arr_res < drv_arr_lumped - 1.0e-12f,
            "DmpCeffCalculator must shield far capacitance and reduce driver gate delay");
      check(snk_slew_res > drv_slew_res,
            "DmpDelayCalculator::receiverResponse must degrade sink slew across resistive RC");
      tv.setNetRcTree(rc);
      tv.updateIncremental();
    }

    // 9. Verify live 2D CheckDelayCalculator updates setup/hold requireds as data slew degrades
    {
      const ieco::NetId n5 = dv.findNet("n5");
      const ieco::PinId b2_y = dv.findInstPin(dv.findInst("u_b2"), "Y");
      const float req_setup_fast = tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float req_hold_fast = tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      const float dslew_fast = tv.pinSlew(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);

      ieco::NetRcTree slow_n5;
      slow_n5.net = n5;
      slow_n5.node_pins = {b2_y, ieco::kInvalidId, ff2_d};
      slow_n5.node_cap_f = {0.0, 25e-15, 25e-15};
      slow_n5.segments = {{0, 1, 1200.0, 0.0}, {1, 2, 1200.0, 0.0}};
      tv.setNetRcTree(slow_n5);
      tv.updateIncremental();
      const float req_setup_slow = tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float req_hold_slow = tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      const float dslew_slow = tv.pinSlew(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      std::cout << "Live 2D CheckDelayCalculator: data_slew " << (dslew_fast * 1e12) << "->"
                << (dslew_slow * 1e12) << " ps, setup_req " << (req_setup_fast * 1e12) << "->"
                << (req_setup_slow * 1e12) << " ps, hold_req " << (req_hold_fast * 1e12) << "->"
                << (req_hold_slow * 1e12) << " ps\n";
      check(dslew_slow > dslew_fast + 20e-12f, "expected slower data slew on n5");
      check(req_setup_slow < req_setup_fast - 1e-12f,
            "slower data slew must increase setup constraint (lower setup required time)");
      check(req_hold_slow > req_hold_fast + 1e-12f,
            "slower data slew must increase hold constraint (higher hold required time)");
      tv.clearNetParasitics(n5);
      tv.updateIncremental();
    }

    // 10. Verify OCV propagated clock tree + LCA CPPR credit
    {
      const ieco::NetId clk_net = dv.findNet("clk");
      const ieco::PinId clk_port = dv.netDriverPin(clk_net);
      const ieco::PinId ff1_ck = dv.findInstPin(dv.findInst("u_ff1"), "CK");
      auto& derates = STADM.getDatabase().sdc().timingDerates();
      derates.set(ista::AnalysisType::kMax, true, ista::TransType::kRise, ista::DerateDelay::kNet, 1.10);
      derates.set(ista::AnalysisType::kMin, true, ista::TransType::kRise, ista::DerateDelay::kNet, 0.90);
      ieco::NetRcTree clk_rc;
      clk_rc.net = clk_net;
      // Shared trunk 0->1 (1000 Ohm, 20fF), then branch 1->ff1_ck and 1->ff2_ck
      clk_rc.node_pins = {clk_port, ieco::kInvalidId, ff1_ck, ff2_ck};
      clk_rc.node_cap_f = {0.0, 20e-15, 0.0, 0.0};
      clk_rc.segments = {{0, 1, 1000.0, 10e-15}, {1, 2, 200.0, 4e-15}, {1, 3, 200.0, 4e-15}};
      tv.setNetRcTree(clk_rc);
      tv.setPropagatedClock(true);
      tv.updateIncremental();
      // Same-pin LCA CPPR credit (ff1_ck vs ff1_ck) must equal late-early clock spread (> 0)
      const float cppr_self = tv.clockCpprCredit(ff1_ck, ff1_ck, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      std::cout << "OCV LCA CPPR credit (self-clock)=" << (cppr_self * 1e12) << " ps\n";
      check(cppr_self > 1.0e-12f, "expected positive OCV CPPR credit on derated resistive clock tree");
      tv.setPropagatedClock(false);
      tv.clearNetParasitics(clk_net);
    }

    // 11. Verify SDC set_dont_touch sync from iSTA -> DesignView
    {
      auto& sdc = STADM.getDatabase().sdc();
      sdc.dontTouchInsts().insert("u_b2");
      sdc.dontTouchNets().insert("n5");
      tv.syncFromAuthoritativeSta();
      check(dv.isInstDontTouch(dv.findInst("u_b2")),
            "SDC dontTouchInsts must sync into DesignView::isInstDontTouch");
      check(dv.isDontTouchNet(dv.findNet("n5")),
            "SDC dontTouchNets must sync into DesignView::isDontTouchNet");
      sdc.dontTouchInsts().erase("u_b2");
      sdc.dontTouchNets().erase("n5");
      dv.setDontTouchInst(dv.findInst("u_b2"), false);
      dv.setDontTouchNet(dv.findNet("n5"), false);
    }

    // 12. Verify in-place replaceMaster committed inside TrialScope is NOT silently dropped
    //     even when EventBus callbacks are paused and caller does not call markDirtyInst/Net.
    {
      const ieco::MasterId orig_b1_master = dv.instMaster(u_b1);
      const float arr_before = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const auto m_before = tv.globalMetrics();
      {
        ieco::ScopedCallbackPause pause(session.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b2), "in-place commit replaceMaster failed");
        (void)scope.evaluateTrial();
        const auto full = scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
        check(full.valid && full.metrics.setup_wns > m_before.setup_wns, "full trial with paused callbacks");
        tx.commit();
      }
      // Without manual markDirty*, globalMetrics() must trigger incremental recomputation
      const auto m_after_commit = tv.globalMetrics();
      const float arr_after_commit =
          tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(double(arr_after_commit) - double(arr_before)) > 1e-13,
            "in-place replaceMaster committed inside TrialScope was silently dropped!");
      check(m_after_commit.setup_wns >= m_before.setup_wns - 1e-13f,
            "expected upsized BUFX2 commit to preserve/improve setup_wns");
      // Verify exact parity against full propagation
      const float arr_inc = arr_after_commit;
      tv.syncFromAuthoritativeSta();
      const float arr_full = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(double(arr_inc) - double(arr_full)) < 1e-13,
            "post-TrialScope-commit incremental arrival must match full propagation");
      // Restore original master
      check(dv.replaceMaster(u_b1, orig_b1_master), "restore orig master failed");
      tv.updateIncremental();
    }

    // 13. Verify O(|dirty|) incremental DRV counts match full propagation bit-for-bit
    {
      ieco::NetRcTree heavy_rc;
      heavy_rc.net = n2;
      heavy_rc.node_pins = {b1_y, ieco::kInvalidId, inv1_a};
      heavy_rc.node_cap_f = {0.0, 200e-15, 200e-15};
      heavy_rc.segments = {{0, 1, 2000.0, 50e-15}, {1, 2, 2000.0, 50e-15}};
      tv.setNetRcTree(heavy_rc);
      tv.updateIncremental();
      const auto inc_heavy = tv.globalMetrics();
      tv.syncFromAuthoritativeSta();
      const auto full_heavy = tv.globalMetrics();
      check(inc_heavy.slew_violations == full_heavy.slew_violations &&
                inc_heavy.cap_violations == full_heavy.cap_violations &&
                inc_heavy.fanout_violations == full_heavy.fanout_violations,
            "incremental DRV counts must match full propagation after heavy RC load");
      check(inc_heavy.slew_violations > 0 || inc_heavy.cap_violations > 0,
            "expected heavy RC load to trigger at least one DRV violation");

      // Upsize driver to BUFX2 incrementally and clear heavy RC -> DRV must drop in lockstep
      const ieco::MasterId orig_b1_m = dv.instMaster(u_b1);
      check(dv.replaceMaster(u_b1, m_b2), "DRV test replaceMaster failed");
      tv.setNetRcTree(rc);
      tv.updateIncremental();
      const auto inc_clean = tv.globalMetrics();
      tv.syncFromAuthoritativeSta();
      const auto full_clean = tv.globalMetrics();
      check(inc_clean.slew_violations == full_clean.slew_violations &&
                inc_clean.cap_violations == full_clean.cap_violations &&
                inc_clean.fanout_violations == full_clean.fanout_violations,
            "incremental DRV counts must match full propagation after clearing heavy RC");
      check(dv.replaceMaster(u_b1, orig_b1_m), "DRV test restore master failed");
      tv.updateIncremental();
    }

    // 14. Verify min-corner Liberty shared cache survives detach/re-attach with exact parity
    {
      const float early_before =
          tv.pinArrival(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      const float hold_req_before =
          tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      tv.detach();
      check(!tv.isAttached(), "expected detached TimingView");
      check(tv.attachFromCurrentIsta(), "re-attach TimingView failed");
      check(tv.loadMinCornerLiberty({min_lib.string()}),
            "cached loadMinCornerLiberty after re-attach failed");
      check(tv.hasDualCorner(), "expected dual-corner active after cached re-attach");
      tv.setNetRcTree(rc);
      tv.updateIncremental();
      const float early_after =
          tv.pinArrival(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      const float hold_req_after =
          tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      check(std::abs(double(early_after) - double(early_before)) < 1e-13,
            "cached min-corner Liberty early arrival drifted after re-attach");
      check(std::abs(double(hold_req_after) - double(hold_req_before)) < 1e-13,
            "cached min-corner Liberty hold required drifted after re-attach");
    }

    // 15. Verify data-path SDC OCV derate (cell + net + check) in full & incremental propagation
    {
      const float late_arr_nom =
          tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float early_arr_nom =
          tv.pinArrival(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      const float setup_req_nom =
          tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float hold_req_nom =
          tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);

      auto& derates = STADM.getDatabase().sdc().timingDerates();
      for (auto tr : {ista::TransType::kRise, ista::TransType::kFall}) {
        derates.set(ista::AnalysisType::kMax, false, tr, ista::DerateDelay::kCell, 1.10);
        derates.set(ista::AnalysisType::kMax, false, tr, ista::DerateDelay::kNet, 1.15);
        derates.set(ista::AnalysisType::kMax, false, tr, ista::DerateDelay::kCheck, 1.10);
        derates.set(ista::AnalysisType::kMin, false, tr, ista::DerateDelay::kCell, 0.90);
        derates.set(ista::AnalysisType::kMin, false, tr, ista::DerateDelay::kNet, 0.85);
        derates.set(ista::AnalysisType::kMin, false, tr, ista::DerateDelay::kCheck, 1.10);
      }
      tv.syncFromAuthoritativeSta();
      const float late_arr_der =
          tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float early_arr_der =
          tv.pinArrival(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      const float setup_req_der =
          tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float hold_req_der =
          tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
      std::cout << "Data-path OCV derate: late_arr " << (late_arr_nom * 1e12) << "->"
                << (late_arr_der * 1e12) << " ps, early_arr " << (early_arr_nom * 1e12) << "->"
                << (early_arr_der * 1e12) << " ps\n";
      check(late_arr_der > late_arr_nom + 10e-12f,
            "late data-path OCV derate (1.10x cell, 1.15x net) must increase late arrival");
      check(early_arr_der < early_arr_nom - 5e-12f,
            "early data-path OCV derate (0.90x cell, 0.85x net) must decrease early arrival");
      check(setup_req_der < setup_req_nom - 1e-12f,
            "setup check OCV derate (1.10x) must tighten setup required time");
      check(hold_req_der > hold_req_nom + 1e-12f,
            "hold check OCV derate (1.10x) must tighten hold required time");

      // Forward arrival vs backward required slack must agree on internal pins (single chain!)
      const float ep_setup_slack = setup_req_der - late_arr_der;
      const float b1y_setup_slack =
          tv.pinRequired(b1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
          tv.pinArrival(b1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float inv1a_setup_slack =
          tv.pinRequired(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
          tv.pinArrival(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(double(b1y_setup_slack) - double(ep_setup_slack)) < 1e-12,
            "full propagation backward required mismatch under data-path OCV derate");
      check(std::abs(double(inv1a_setup_slack) - double(ep_setup_slack)) < 1e-12,
            "full propagation net backward required mismatch under data-path OCV derate");

      // Verify incremental update preserves exact derated forward/backward parity
      const ieco::MasterId orig_b1_m = dv.instMaster(u_b1);
      check(dv.replaceMaster(u_b1, m_b2), "OCV inc replaceMaster failed");
      tv.updateIncremental();
      const float inc_ep_slack =
          tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
          tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float inc_b1y_slack =
          tv.pinRequired(b1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
          tv.pinArrival(b1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(double(inc_b1y_slack) - double(inc_ep_slack)) < 1e-12,
            "incremental backward required mismatch under data-path OCV derate");
      tv.syncFromAuthoritativeSta();
      const float full_ep_slack =
          tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
          tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(double(inc_ep_slack) - double(full_ep_slack)) < 1e-12,
            "incremental vs full slack mismatch under data-path OCV derate");

      // Restore master and reset data-path derates to unity
      check(dv.replaceMaster(u_b1, orig_b1_m), "OCV restore master failed");
      for (auto tr : {ista::TransType::kRise, ista::TransType::kFall}) {
        derates.set(ista::AnalysisType::kMax, false, tr, ista::DerateDelay::kCell, 1.0);
        derates.set(ista::AnalysisType::kMax, false, tr, ista::DerateDelay::kNet, 1.0);
        derates.set(ista::AnalysisType::kMax, false, tr, ista::DerateDelay::kCheck, 1.0);
        derates.set(ista::AnalysisType::kMin, false, tr, ista::DerateDelay::kCell, 1.0);
        derates.set(ista::AnalysisType::kMin, false, tr, ista::DerateDelay::kNet, 1.0);
        derates.set(ista::AnalysisType::kMin, false, tr, ista::DerateDelay::kCheck, 1.0);
      }
      tv.syncFromAuthoritativeSta();
    }

    // 16. Verify ICG equivalence groups same-polarity ICGs and separates posedge vs negedge
    {
      const ieco::MasterId m_icg05 = dv.findMaster("ICGX0P5");
      const ieco::MasterId m_icg4 = dv.findMaster("ICGX4");
      const ieco::MasterId m_icgn05 = dv.findMaster("ICGNX0P5");
      check(m_icg05 != ieco::kInvalidId && m_icg4 != ieco::kInvalidId &&
                m_icgn05 != ieco::kInvalidId,
            "missing ICG masters in DesignView");
      check(tv.isMasterClockGating(m_icg05) && tv.isMasterClockGating(m_icg4) &&
                tv.isMasterClockGating(m_icgn05),
            "expected all ICG masters to report isMasterClockGating == true");
      check(!tv.isMasterClockGating(m_b2), "BUFX2 must not be classified as ICG");
      const auto pos_eq = tv.equivMasters(m_icg05);
      const auto neg_eq = tv.equivMasters(m_icgn05);
      const bool pos_has_icg4 =
          std::find(pos_eq.begin(), pos_eq.end(), m_icg4) != pos_eq.end();
      const bool pos_has_neg =
          std::find(pos_eq.begin(), pos_eq.end(), m_icgn05) != pos_eq.end();
      const bool neg_has_pos =
          std::find(neg_eq.begin(), neg_eq.end(), m_icg05) != neg_eq.end() ||
          std::find(neg_eq.begin(), neg_eq.end(), m_icg4) != neg_eq.end();
      std::cout << "ICG equiv groups: pos_size=" << pos_eq.size()
                << ", neg_size=" << neg_eq.size() << "\n";
      check(pos_has_icg4, "ICGX0P5 equiv group must include same-polarity ICGX4");
      check(!pos_has_neg, "ICGX0P5 equiv group must NOT include negedge ICGNX0P5");
      check(!neg_has_pos, "ICGNX0P5 equiv group must NOT include posedge ICGX*");

      // Vary only the modeled logic of the otherwise compatible pair.
      auto& cells = STADM.getDatabase().liberty().get_cell_map();
      auto& weak = cells.at("ICGX0P5");
      auto& strong = cells.at("ICGX4");
      auto& weak_fn = weak.get_port_map().at("ECK").get_function_expression();
      auto& strong_fn = strong.get_port_map().at("ECK").get_function_expression();
      auto check_singletons = [&](const std::string& message) {
        tv.syncFromAuthoritativeSta();
        check(tv.equivMasters(m_icg05) == std::vector<ieco::MasterId>{m_icg05} &&
                  tv.equivMasters(m_icg4) == std::vector<ieco::MasterId>{m_icg4}, message);
      };
      strong_fn.get_term_list().emplace_back().set_operation_type(ista::LogicOperationType::kNot);
      check_singletons("ICGs with different output functions must not be equivalent");
      strong_fn.get_term_list().pop_back();

      const auto weak_output = std::exchange(weak_fn, {});
      const auto strong_output = std::exchange(strong_fn, {});
      check_singletons("ICGs without output functions must remain singletons");
      weak_fn = weak_output;
      strong_fn = strong_output;

      // Simulate statetable-only ICGs by removing both modeled latch groups.
      auto weak_groups = std::exchange(weak.get_sequential_groups(), {});
      auto strong_groups = std::exchange(strong.get_sequential_groups(), {});
      check_singletons("ICGs without modeled sequential groups must remain singletons");
      weak.get_sequential_groups() = std::move(weak_groups);
      strong.get_sequential_groups() = std::move(strong_groups);
      tv.syncFromAuthoritativeSta();
      check(tv.equivMasters(m_icg05) == pos_eq, "restored latch-based ICGs must be equivalent");
    }

    // 17. Verify NetRcExtractor handles > INT32_MAX DBU coordinate spans without int32_t overflow (IRT-P0-05)
    {
      check(dv.moveInst(u_b1, ieco::PointDbu{-1200000000, -1200000000}, dv.instOrient(u_b1), dv.instStatus(u_b1)),
            "moveInst extreme negative DBU failed");
      const ieco::InstId u_inv1 = dv.findInst("u_inv1");
      check(dv.moveInst(u_inv1, ieco::PointDbu{1200000000, 1200000000}, dv.instOrient(u_inv1), dv.instStatus(u_inv1)),
            "moveInst extreme positive DBU failed");
      ieco::RouteTree3D huge_rt;
      huge_rt.net = n2;
      const auto p0 = dv.pinLocation(b1_y);
      const auto p1 = dv.pinLocation(inv1_a);
      huge_rt.segments.push_back({p0.x, p0.y, 0, p1.x, p0.y, 0});
      huge_rt.segments.push_back({p1.x, p0.y, 0, p1.x, p1.y, 0});
      const ieco::NetRcTree huge_rc = ieco::extractNetRcFromSegments(dv, huge_rt);
      check(huge_rc.net == n2 && !huge_rc.segments.empty(), "extractNetRcFromSegments on > INT32_MAX span failed");
      for (const auto& seg : huge_rc.segments) {
        check(std::isfinite(seg.resistance_ohm) && seg.resistance_ohm > 0.0
                  && std::isfinite(seg.capacitance_f) && seg.capacitance_f > 0.0,
              "expected positive finite R/C across > INT32_MAX DBU span");
      }
      tv.setNetRcTree(huge_rc);
      tv.updateIncremental();
      const float extreme_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::isfinite(extreme_arr) && extreme_arr > 0.0f,
            "expected finite positive arrival across > INT32_MAX DBU net span");
    }

    session.flushAllAndDetach();
    STAI.destroySTA();
    auto runFixture = [&](const char* def, const char* sdc, auto test) {
      writeText(def_path, def);
      writeText(sdc_path, sdc);
      dmInst->reset();
      dmInst->init("");
      dmInst->readLef({tech_lef.string(), cell_lef.string()}, true);
      dmInst->readDef(def_path.string());
      dmInst->readLib({max_lib.string()});
      dmInst->get_config().set_sdc_path(sdc_path.string());
      check(STAI.initSTA(sta_cfg), "fixture STA initialization");
      STAI.runSTA();
      ieco::EcoSession fixture;
      check(fixture.design().attachFromCurrentIdm() && fixture.timing().attachFromCurrentIsta(),
            "fixture attachment");
      test(fixture.design(), fixture.timing());
      fixture.flushAllAndDetach();
      STAI.destroySTA();
    };
    runFixture(kMixedDef, kMixedSdc, testMixed);
    runFixture(kCombDef, "# No periodic clock\n", testCombinational);
    testCornerRoles(work_dir);
    testPinThreeStateAndSequentialSync(work_dir);
    testCheckCoverageAndFeedback(work_dir);
    testTransitionCoverage(work_dir);
    testConditionalModels(work_dir);
    fs::remove_all(work_dir);
    std::cout << "ieco_ista_inc_test PASSED\n";
    return 0;
  } catch (...) {
    STAI.destroySTA();
    fs::remove_all(work_dir);
    throw;
  }
}
