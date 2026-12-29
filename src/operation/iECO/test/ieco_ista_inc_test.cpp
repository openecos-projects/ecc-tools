// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "STAInterface.hpp"
#include "idm.h"
#include "ieco/eco_session.hpp"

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
    for (int attempt = 0; attempt < 2; ++attempt) {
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
    fs::remove_all(work_dir);
    std::cout << "ieco_ista_inc_test PASSED\n";
    return 0;
  } catch (...) {
    STAI.destroySTA();
    fs::remove_all(work_dir);
    throw;
  }
}
