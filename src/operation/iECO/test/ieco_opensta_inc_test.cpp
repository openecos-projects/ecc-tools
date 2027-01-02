// SPDX-License-Identifier: MulanPSL-2.0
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
  if (!cond) throw std::runtime_error("ieco_opensta_inc_test failed: " + msg);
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

MACRO BUFX1Z
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Z
END BUFX1Z

MACRO DUAL1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.4 0.55 0.6 ; END END Z
END DUAL1

MACRO DUAL2
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.4 0.55 0.6 ; END END Z
END DUAL2

MACRO BUF_DONTUSE
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
END BUF_DONTUSE

MACRO INVX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
END INVX1

MACRO TINVX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN OE DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.20 0.4 0.30 0.6 ; END END OE
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.4 0.55 0.6 ; END END Y
END TINVX1

MACRO NAND3X1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.800 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.20 0.4 0.30 0.6 ; END END B
  PIN C DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.35 0.4 0.45 0.6 ; END END C
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.4 0.75 0.6 ; END END Y
END NAND3X1

MACRO AOI221X4
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END B
  PIN C DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.4 0.55 0.6 ; END END C
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.4 0.75 0.6 ; END END D
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.85 0.4 0.95 0.6 ; END END E
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.05 0.4 1.15 0.6 ; END END Y
END AOI221X4

MACRO AOI222X4
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END B
  PIN C DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.4 0.55 0.6 ; END END C
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.4 0.75 0.6 ; END END D
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.85 0.4 0.95 0.6 ; END END E
  PIN F DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.05 0.4 1.15 0.6 ; END END F
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.25 0.4 1.35 0.6 ; END END Y
END AOI222X4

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

END LIBRARY
)LEF";

std::string makeLiberty(const std::string& lib_name, double voltage, double temp,
                        double delay_scale) {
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
      "  cell (BUFX1Z) {\n"
      "    area : 0.40; cell_leakage_power : 10.0;\n"
      "    pin (A) { direction : input; capacitance : 0.004; max_transition : 300.0; }\n"
      "    pin (Z) { direction : output; function : \"A\"; max_capacitance : 0.050; max_transition : 300.0;\n"
      "      timing () { related_pin : \"A\"; timing_sense : positive_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(70) + ", " + d(220) + "\", \"" + d(95) + ", " + d(280) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(68) + ", " + d(216) + "\", \"" + d(93) + ", " + d(276) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(30) + ", " + d(130) + "\", \"" + d(45) + ", " + d(170) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(28) + ", " + d(126) + "\", \"" + d(43) + ", " + d(166) + "\"); }\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  cell (BUF_DONTUSE) {\n"
      "    dont_use : true; area : 0.40; cell_leakage_power : 12.0;\n"
      "    pin (A) { direction : input; capacitance : 0.004; max_transition : 300.0; }\n"
      "    pin (Y) { direction : output; function : \"A\"; max_capacitance : 0.100; max_transition : 300.0;\n"
      "      timing () { related_pin : \"A\"; timing_sense : positive_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(45) + ", " + d(125) + "\", \"" + d(65) + ", " + d(165) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(43) + ", " + d(121) + "\", \"" + d(63) + ", " + d(161) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(22) + ", " + d(92) + "\", \"" + d(37) + ", " + d(122) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(20) + ", " + d(88) + "\", \"" + d(35) + ", " + d(118) + "\"); }\n"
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
      "  cell (TINVX1) {\n"
      "    area : 0.60; cell_leakage_power : 11.0;\n"
      "    pin (A) { direction : input; capacitance : 0.003; max_transition : 300.0; }\n"
      "    pin (OE) { direction : input; capacitance : 0.003; max_transition : 300.0; }\n"
      "    pin (Y) { direction : output; three_state : \"!OE\"; function : \"!A\"; max_capacitance : 0.100; max_transition : 300.0;\n"
      "      timing () { related_pin : \"A\"; timing_sense : negative_unate; timing_type : combinational;\n"
      "        cell_rise (lut_2x2) { values (\"" + d(32) + ", " + d(92) + "\", \"" + d(47) + ", " + d(122) + "\"); }\n"
      "        cell_fall (lut_2x2) { values (\"" + d(30) + ", " + d(88) + "\", \"" + d(45) + ", " + d(118) + "\"); }\n"
      "        rise_transition (lut_2x2) { values (\"" + d(17) + ", " + d(72) + "\", \"" + d(29) + ", " + d(97) + "\"); }\n"
      "        fall_transition (lut_2x2) { values (\"" + d(16) + ", " + d(68) + "\", \"" + d(27) + ", " + d(92) + "\"); }\n"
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
      "  cell (AOI221X4) {\n"
      "    pin (A) { direction : input; capacitance : 0.002; }\n"
      "    pin (B) { direction : input; capacitance : 0.002; }\n"
      "    pin (C) { direction : input; capacitance : 0.002; }\n"
      "    pin (D) { direction : input; capacitance : 0.002; }\n"
      "    pin (E) { direction : input; capacitance : 0.002; }\n"
      "    pin (Y) { direction : output; function : \"(!A * !C * !E) + (!A * !D * !E) + (!B * !C * !E) + (!B * !D * !E)\"; }\n"
      "  }\n"
      "  cell (AOI222X4) {\n"
      "    pin (A) { direction : input; capacitance : 0.002; }\n"
      "    pin (B) { direction : input; capacitance : 0.002; }\n"
      "    pin (C) { direction : input; capacitance : 0.002; }\n"
      "    pin (D) { direction : input; capacitance : 0.002; }\n"
      "    pin (E) { direction : input; capacitance : 0.002; }\n"
      "    pin (F) { direction : input; capacitance : 0.002; }\n"
      "    pin (Y) { direction : output; function : \"(!A * !C * !E) + (!A * !C * !F) + (!A * !D * !E) + (!A * !D * !F) + (!B * !C * !E) + (!B * !C * !F) + (!B * !D * !E) + (!B * !D * !F)\"; }\n"
      "  }\n"
      "  cell (DFFX1) {\n"
      "    area : 1.60; cell_leakage_power : 40.0;\n"
      "    ff (IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; }\n"
      "    pin (CK) { direction : input; clock : true; capacitance : 0.006; }\n"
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
      "}\n";
  // Output-to-output timing, as in a carry output driving an internal
  // sum arc. The two masters differ *only* on Y -> Z.
  auto dual = [&](const std::string& name, double second_ps) {
    auto table = [](const std::string& what, const std::string& v) {
      const std::string row = "\"" + v + ", " + v + "\"";
      return "        " + what + " (lut_2x2) { values (" + row + ", " + row + "); }\n";
    };
    auto arc = [&](const std::string& from, double ps) {
      return "      timing () { related_pin : \"" + from +
             "\"; timing_sense : negative_unate; timing_type : combinational;\n" +
             table("cell_rise", d(ps)) + table("cell_fall", d(ps)) +
             table("rise_transition", d(20)) + table("fall_transition", d(20)) + "      }\n";
    };
    return "  cell (" + name + ") {\n"
           "    area : 0.60;\n"
           "    pin (A) { direction : input; capacitance : 0.003; }\n"
           "    pin (Y) { direction : output; function : \"!A\";\n" + arc("A", 20) + "    }\n"
           "    pin (Z) { direction : output; function : \"A\";\n" + arc("Y", second_ps) +
           "    }\n  }\n";
  };
  s.insert(s.rfind('}'), dual("DUAL1", 70) + dual("DUAL2", 20));
  return s;
}

// Flat hierarchical + bus-bit DEF netlist (matching real physical synthesis DEF outputs)
const char* kDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN opensta_inc_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 1000 1000 N DO 80 BY 1 STEP 200 0 ;
ROW ROW_1 core 1000 2000 FS DO 80 BY 1 STEP 200 0 ;
PINS 5 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 1000 ) N ;
  - din[0] + NET din[0] + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
  - din[1] + NET din[1] + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 3000 ) N ;
  - dout[0] + NET dout[0] + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 2000 ) N ;
  - dout[1] + NET dout[1] + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 3000 ) N ;
END PINS
COMPONENTS 7 ;
  - u_core/u_ff1 DFFX1 + PLACED ( 2000 1000 ) N ;
  - u_core/u_b1 BUFX1 + PLACED ( 4000 1000 ) N ;
  - u_core/u_inv1 INVX1 + PLACED ( 6000 1000 ) N ;
  - u_core/u_inv2 INVX1 + PLACED ( 8000 1000 ) N ;
  - u_core/u_b2 BUFX1 + PLACED ( 10000 1000 ) N ;
  - u_core/u_ff2 DFFX1 + PLACED ( 12000 1000 ) N ;
  - u_core/u_ff3 DFFX1 + PLACED ( 12000 2000 ) N ;
END COMPONENTS
NETS 10 ;
  - clk ( PIN clk ) ( u_core/u_ff1 CK ) ( u_core/u_ff2 CK ) ( u_core/u_ff3 CK ) + USE CLOCK ;
  - din[0] ( PIN din[0] ) ( u_core/u_ff1 D ) + USE SIGNAL ;
  - din[1] ( PIN din[1] ) ( u_core/u_ff3 D ) + USE SIGNAL ;
  - u_core/n1 ( u_core/u_ff1 Q ) ( u_core/u_b1 A ) + USE SIGNAL ;
  - u_core/n2 ( u_core/u_b1 Y ) ( u_core/u_inv1 A ) + USE SIGNAL ;
  - u_core/n3 ( u_core/u_inv1 Y ) ( u_core/u_inv2 A ) + USE SIGNAL ;
  - u_core/n4 ( u_core/u_inv2 Y ) ( u_core/u_b2 A ) + USE SIGNAL ;
  - u_core/n5 ( u_core/u_b2 Y ) ( u_core/u_ff2 D ) + USE SIGNAL ;
  - dout[0] ( u_core/u_ff2 Q ) ( PIN dout[0] ) + USE SIGNAL ;
  - dout[1] ( u_core/u_ff3 Q ) ( PIN dout[1] ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF";

const char* kSdcBase = R"SDC(
create_clock -name core_clk -period 250.0 [get_ports clk]
set_input_delay -clock core_clk 10.0 [get_ports {din[*]}]
set_input_transition 20.0 [get_ports {din[*]}]
set_output_delay -clock core_clk 15.0 [get_ports {dout[*]}]
set_load 0.010 [get_ports {dout[*]}]
)SDC";

const char* kSdcFalsePath = R"SDC(
create_clock -name core_clk -period 250.0 [get_ports clk]
set_input_delay -clock core_clk 10.0 [get_ports {din[*]}]
set_input_transition 20.0 [get_ports {din[*]}]
set_output_delay -clock core_clk 15.0 [get_ports {dout[*]}]
set_load 0.010 [get_ports {dout[*]}]
set_false_path -from [get_pins u_core/u_ff1/CK] -to [get_pins u_core/u_ff2/D]
)SDC";

const char* kSdcMulticycle = R"SDC(
create_clock -name core_clk -period 250.0 [get_ports clk]
set_input_delay -clock core_clk 10.0 [get_ports {din[*]}]
set_input_transition 20.0 [get_ports {din[*]}]
set_output_delay -clock core_clk 15.0 [get_ports {dout[*]}]
set_load 0.010 [get_ports {dout[*]}]
set_multicycle_path -setup 2 -from [get_pins u_core/u_ff1/CK] -to [get_pins u_core/u_ff2/D]
)SDC";

}  // namespace

int main() {
  check(ieco::TimingView::isOpenStaAvailable(), "OpenSTA must be compiled into this test target");

  const fs::path work_dir =
      fs::temp_directory_path() / ("ecc_ieco_opensta_inc_" + std::to_string(getpid()));
  fs::create_directories(work_dir);

  try {
    const fs::path tech_lef = work_dir / "tech.lef";
    const fs::path cell_lef = work_dir / "cells.lef";
    const fs::path max_lib = work_dir / "typ.lib";
    const fs::path min_lib = work_dir / "min.lib";
    const fs::path def_path = work_dir / "design.def";
    const fs::path sdc_base = work_dir / "base.sdc";
    const fs::path sdc_fp = work_dir / "false_path.sdc";
    const fs::path sdc_mcp = work_dir / "multicycle.sdc";

    writeText(tech_lef, kTechLef);
    writeText(cell_lef, kCellLef);
    writeText(max_lib, makeLiberty("typ_lib", 0.70, 25.0, 1.0));
    writeText(min_lib, makeLiberty("min_lib", 0.77, 0.0, 0.55));
    writeText(def_path, kDef);
    writeText(sdc_base, kSdcBase);
    writeText(sdc_fp, kSdcFalsePath);
    writeText(sdc_mcp, kSdcMulticycle);

    dmInst->init("");
    check(dmInst->readLef({tech_lef.string(), cell_lef.string()}, /*init_service=*/true),
          "readLef failed");
    check(dmInst->readDef(def_path.string()), "readDef failed");

    // Also initialize iSTA so we can directly verify dual-backend parity (ista_inc vs opensta_inc)
    dmInst->readLib({max_lib.string()});
    dmInst->get_config().set_sdc_path(sdc_base.string());
    std::map<std::string, std::any> sta_cfg;
    sta_cfg["-temp_directory_path"] = (work_dir / "sta_work").string();
    check(STAI.initSTA(sta_cfg), "STAI.initSTA failed");
    STAI.runSTA();

    ieco::EcoSession sess_ista;
    check(sess_ista.design().attachFromCurrentIdm(), "sess_ista design attach failed");
    check(sess_ista.timing().attachFromCurrentIsta(), "sess_ista timing attach failed");
    check(sess_ista.timing().loadMinCornerLiberty({min_lib.string()}),
          "sess_ista loadMinCornerLiberty failed");

    ieco::EcoSession sess_opensta;
    check(sess_opensta.design().attachFromCurrentIdm(), "sess_opensta design attach failed");
    ieco::OpenStaAttachConfig ocfg;
    ocfg.max_lib_paths = {max_lib.string()};
    ocfg.min_lib_paths = {min_lib.string()};
    ocfg.sdc_path = sdc_base.string();
    ocfg.thread_count = 2;
    check(sess_opensta.timing().attachFromOpenSta(ocfg), "attachFromOpenSta failed");
    check(sess_opensta.timing().activeBackend() == ieco::TimingBackendKind::kOpenSta,
          "activeBackend must be kOpenSta");
    check(sess_opensta.timing().hasDualCorner(), "OpenSTA must report hasDualCorner=true");

    auto& dv = sess_opensta.design();
    auto& tv = sess_opensta.timing();
    auto& tv_ista = sess_ista.timing();

    // 1. Parity checks: clock period, setup WNS, pin arrival/required/slack/slew
    check(std::abs(tv.primaryClockPeriod() - 250e-12f) < 1e-13f,
          "primaryClockPeriod must match 250ps");

    const ieco::InstId ff2 = dv.findInst("u_core/u_ff2");
    const ieco::PinId ff2_d = dv.findInstPin(ff2, "D");
    const ieco::PinId ff2_ck = dv.findInstPin(ff2, "CK");
    const ieco::InstId u_b1 = dv.findInst("u_core/u_b1");
    const ieco::InstId u_b2 = dv.findInst("u_core/u_b2");
    check(ff2 != ieco::kInvalidId && ff2_d != ieco::kInvalidId && ff2_ck != ieco::kInvalidId,
          "failed to locate hierarchical instance u_core/u_ff2 pins");

    check(tv.isEndpointPin(ff2_d), "u_core/u_ff2/D must be an endpoint");
    check(tv.isClockPin(ff2_ck), "u_core/u_ff2/CK must be a clock pin");
    check(tv.isClockNet(dv.findNet("clk")), "clk must be a clock net");

    const auto m_opensta = tv.globalMetrics();
    const auto m_ista = tv_ista.globalMetrics();
    const ieco::PinId ista_ff2_d =
        sess_ista.design().findInstPin(sess_ista.design().findInst("u_core/u_ff2"), "D");
    const float arr_opensta = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    const float arr_ista =
        tv_ista.pinArrival(ista_ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    const float slk_opensta = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
    const float slk_ista = tv_ista.pinWorstSlack(ista_ff2_d, ieco::CornerMode::kLate);
    std::cout << "[PARITY] OpenSTA setup_wns=" << (m_opensta.setup_wns * 1e12f)
              << "ps arr=" << (arr_opensta * 1e12f) << "ps slk=" << (slk_opensta * 1e12f)
              << "ps | iSTA_inc setup_wns=" << (m_ista.setup_wns * 1e12f)
              << "ps arr=" << (arr_ista * 1e12f) << "ps slk=" << (slk_ista * 1e12f) << "ps\n";

    check(std::isfinite(arr_opensta) && arr_opensta > 100e-12f,
          "OpenSTA arrival at ff2/D must be finite and positive");
    check(std::abs(arr_opensta - arr_ista) < 15e-12f,
          "OpenSTA and iSTA_inc arrival at ff2/D must agree within 15ps");
    check(std::abs(slk_opensta - slk_ista) < 15e-12f,
          "OpenSTA and iSTA_inc worst setup slack must agree within 15ps");

    // 2. Cell modeling, Liberty dont_use, three-state, equivMasters, NLDM, FuncExpr
    const ieco::MasterId m_b1 = dv.findMaster("BUFX1");
    const ieco::MasterId m_b2 = dv.findMaster("BUFX2");
    const ieco::MasterId m_du = dv.findMaster("BUF_DONTUSE");
    const ieco::MasterId m_inv = dv.findMaster("INVX1");
    const ieco::MasterId m_tinv = dv.findMaster("TINVX1");
    const ieco::MasterId m_nand3 = dv.findMaster("NAND3X1");
    const ieco::MasterId m_icg05 = dv.findMaster("ICGX0P5");
    const ieco::MasterId m_icg4 = dv.findMaster("ICGX4");

    check(dv.isDontUseMaster(m_du), "Liberty dont_use=true must sync into DesignView");
    check(tv.isMasterBuffer(m_b1) && tv.isMasterBuffer(m_b2), "BUFX1/2 must be buffers");
    check(tv.isMasterInverter(m_inv), "INVX1 must be inverter");
    check(tv.isMasterThreeState(m_tinv) && !tv.isMasterThreeState(m_inv),
          "TINVX1 must be detected as three-state");
    check(tv.isMasterClockGating(m_icg05) && tv.isMasterClockGating(m_icg4),
          "ICGX0P5/4 must be clock gating cells");
    check(tv.cmosSeriesStackDepth(m_nand3) == 3u, "NAND3X1 stack depth must be 3");
    check(tv.cmosSeriesStackDepth(dv.findMaster("AOI221X4")) == 3u, "AOI221X4 canonical stack depth");
    check(tv.cmosSeriesStackDepth(dv.findMaster("AOI222X4")) == 3u, "AOI222X4 canonical stack depth");
    check(std::abs(tv.cellLeakagePowerW(m_b1) - 10e-9) < 1e-12, "BUFX1 leakage must be 10nW");
    check(std::abs(tv.masterLibertyArea(m_b2) - 0.80) < 1e-6, "BUFX2 area must be 0.80");

    const auto buf_eq = tv.equivMasters(m_b1);
    check(std::find(buf_eq.begin(), buf_eq.end(), m_b2) != buf_eq.end(),
          "BUFX1 and BUFX2 must be equivalent masters");
    const auto icg_eq = tv.equivMasters(m_icg05);
    check(std::find(icg_eq.begin(), icg_eq.end(), m_icg4) != icg_eq.end(),
          "ICGX0P5 and ICGX4 must be equivalent masters");

    const auto func_nand3 = tv.masterOutputFunction(m_nand3, "Y");
    check(!func_nand3.empty(), "NAND3X1 masterOutputFunction must be non-empty");
    const auto nldm_b1 = tv.masterNldmArcs(m_b1, ieco::CornerMode::kLate);
    check(nldm_b1.size() == 1 && nldm_b1[0].sense == 1 &&
              nldm_b1[0].cell_rise.values_ps.size() == 4,
          "BUFX1 masterNldmArcs must return 2x2 positive_unate table");

    const auto pred = tv.predictCellArc(m_b1, "A", "Y", 10e-15f, 30e-12f,
                                        ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    check(pred.valid && pred.delay_s > 40e-12f && pred.delay_s < 160e-12f,
          "predictCellArc must return valid SI delay");

    // 3. Parasitic RC tree bridge (shared & per-corner)
    const ieco::NetId n2 = dv.findNet("u_core/n2");
    const ieco::PinId b1_y = dv.findInstPin(u_b1, "Y");
    const ieco::PinId inv1_a = dv.findInstPin(dv.findInst("u_core/u_inv1"), "A");
    const float cap_before = tv.netTotalCap(n2, ieco::CornerMode::kLate);
    const float arr_before_rc = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);

    ieco::NetRcTree heavy_rc;
    heavy_rc.net = n2;
    heavy_rc.node_pins = {b1_y, ieco::kInvalidId, inv1_a};
    heavy_rc.node_cap_f = {0.0, 25e-15, 25e-15};
    heavy_rc.segments = {{0, 1, 1200.0, 10e-15}, {1, 2, 1200.0, 10e-15}};
    tv.setNetRcTree(heavy_rc);
    tv.updateIncremental();

    const float cap_after = tv.netTotalCap(n2, ieco::CornerMode::kLate);
    const float elmore = tv.elmoreDelay(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    const float arr_after_rc = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    check(cap_after > cap_before + 50e-15f, "heavy RC tree must increase netTotalCap");
    check(elmore > 10e-12f, "heavy RC tree must produce positive Elmore delay");
    check(arr_after_rc > arr_before_rc + 40e-12f, "heavy RC tree must increase path arrival");

    // Per-corner RC split check
    ieco::NetRcTree light_rc;
    light_rc.net = n2;
    light_rc.node_pins = {b1_y, inv1_a};
    light_rc.node_cap_f = {0.0, 1e-15};
    light_rc.segments = {{0, 1, 10.0, 1e-15}};
    tv.setNetRcTreeForCorner(ieco::CornerMode::kEarly, light_rc);
    tv.updateIncremental();
    const float cap_late = tv.netTotalCap(n2, ieco::CornerMode::kLate);
    const float cap_early = tv.netTotalCap(n2, ieco::CornerMode::kEarly);
    check(cap_late > cap_early + 40e-15f,
          "setNetRcTreeForCorner(kEarly) must keep late cap > early cap");
    tv.clearNetParasitics(n2);
    tv.updateIncremental();

    // 4. findPathEnds + UsefulSkew + PropagatedClock
    const auto ends = tv.findPathEnds(ieco::CornerMode::kLate, 5);
    check(!ends.empty() && !ends[0].path_pins.empty(), "findPathEnds must return valid path pins");

    const float slk_before_skew = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
    tv.setClockLatencyOffset(ff2_ck, 25e-12f);
    tv.updateIncremental();
    const float slk_after_skew = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
    check(std::abs(slk_after_skew - slk_before_skew - 25e-12f) < 1e-13f,
          "capture clock push must not add the falling-edge phase");
    tv.clearClockLatencyOffsets();
    tv.updateIncremental();
    const float slk_restored_skew = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
    check(std::abs(slk_restored_skew - slk_before_skew) < 1e-13f,
          "clearClockLatencyOffsets must restore exact original slack");

    {
      const auto late = ieco::CornerMode::kLate;
      const auto early = ieco::CornerMode::kEarly;
      const auto rise = ieco::RiseFall::kRise;
      const auto fall = ieco::RiseFall::kFall;
      const auto shifted = work_dir / "offset.sdc";
      auto text = std::string(kSdcBase);
      text.insert(text.find("[get_ports clk]"), "-waveform {40 140} ");
      text += "set_clock_latency -source 15 [get_clocks core_clk]\n"
              "set_clock_latency -rise 14 [get_pins u_core/u_ff2/CK]\n"
              "set_clock_latency -fall 40 [get_pins u_core/u_ff2/CK]\n"
              "set_clock_latency -clock core_clk -min -rise 9 [get_pins u_core/u_ff2/CK]\n"
              "set_load -rise 0.021 [all_outputs]\n"
              "set_load -fall 0.012 [all_outputs]\n";
      writeText(shifted, text);
      for (bool independent : {false, true}) {
        auto config = ocfg;
        config.sdc_path = shifted.string();
        if (independent) config.min_sdc_path = sdc_base.string();
        config.propagate_all_clocks = independent;
        check(tv.attachFromOpenSta(config), "attach clock offset fixture");
        tv.updateIncremental();
        auto setup = tv.pinWorstSlack(ff2_d, late);
        auto hold = tv.pinWorstSlack(ff2_d, early);
        for (float delta : {25e-12f, 12e-12f, -8e-12f, 0.0f}) {
          if (delta == 0.0f) tv.clearClockLatencyOffsets();
          else tv.setClockLatencyOffset(ff2_ck, delta);
          tv.updateIncremental();
          check(std::abs(tv.pinWorstSlack(ff2_d, late) - setup - delta) < 1e-13f &&
                    std::abs(tv.pinWorstSlack(ff2_d, early) - hold + delta) < 1e-13f,
                "skew must add only the requested offset and restore the original SDC on clear");
        }
        ieco::PinId output = ieco::kInvalidId;
        for (auto pin : dv.netPins(dv.findNet("dout[0]"))) {
          if (dv.pinIsIoPort(pin)) output = pin;
        }
        check(output != ieco::kInvalidId &&
                  std::abs(tv.pinInputCap(output, late, rise) - 21e-15f) < 1e-17f &&
                  std::abs(tv.pinInputCap(output, late, fall) - 12e-15f) < 1e-17f &&
                  std::abs(tv.pinInputCap(output, early, rise) -
                           (independent ? 10e-15f : 21e-15f)) < 1e-17f,
              "set_load must follow the selected SDC, transition and corner");
      }
      check(tv.attachFromOpenSta(ocfg), "restore after offset fixture");
      tv.updateIncremental();
    }

    // 5. TrialScope 500x randomized rollback (zero drift + fast)
    const auto base_m = tv.globalMetrics();
    const float base_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    double total_us = 0.0;
    constexpr int kTrials = 500;
    for (int t = 0; t < kTrials; ++t) {
      const ieco::InstId seed = (t % 2 == 0) ? u_b1 : u_b2;
      const auto t0 = std::chrono::steady_clock::now();
      {
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&seed, 1));
        check(dv.replaceMaster(seed, m_b2), "trial replaceMaster failed");
        const auto tm = scope.evaluateTrial();
        check(tm.setup_wns >= base_m.setup_wns - 1e-13f,
              "upsizing trial WNS must not regress");
        tx.rollback();
      }
      const auto t1 = std::chrono::steady_clock::now();
      total_us += std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
    const double avg_ms = (total_us / kTrials) / 1000.0;
    const float after_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
    std::cout << "[TRIAL] 500 OpenSTA TrialScope rollbacks avg=" << avg_ms << " ms/trial, drift="
              << std::abs(after_arr - base_arr) * 1e12f << " ps\n";
    check(std::abs(after_arr - base_arr) < 1e-13f,
          "500 TrialScope rollbacks must produce zero arrival drift");

    // 6. Paused-EventBus TrialScope: both in-place replaceMaster commit AND structural insertBuffer
    //    rollback/commit must stay 100% synced with full syncFromAuthoritativeSta()!
    {
      const ieco::PinId b1_a = dv.findInstPin(u_b1, "A");
      const float arr_pre = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float slk_a_pre = tv.pinWorstSlack(b1_a, ieco::CornerMode::kLate);
      const float slk_y_pre = tv.pinWorstSlack(b1_y, ieco::CornerMode::kLate);
      float trial_slk_a = 0.0f;
      float trial_slk_y = 0.0f;
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b2), "paused replaceMaster failed");
        (void)scope.evaluateTrial();
        trial_slk_a = tv.pinWorstSlack(b1_a, ieco::CornerMode::kLate);
        trial_slk_y = tv.pinWorstSlack(b1_y, ieco::CornerMode::kLate);
        check(trial_slk_a > slk_a_pre + 5e-12f,
              "local trial backward required must reflect upsize gain on input pin u_b1/A");
        check(trial_slk_y > slk_y_pre + 5e-12f,
              "local trial forward arrival must reflect upsize gain on output pin u_b1/Y");
        tx.commit();
      }
      const float arr_inc = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float comm_slk_a = tv.pinWorstSlack(b1_a, ieco::CornerMode::kLate);
      const float comm_slk_y = tv.pinWorstSlack(b1_y, ieco::CornerMode::kLate);
      std::cout << "[LOCAL-TRIAL] u_b1/A trial=" << trial_slk_a * 1e12f
                << "ps full=" << comm_slk_a * 1e12f
                << "ps | u_b1/Y trial=" << trial_slk_y * 1e12f
                << "ps full=" << comm_slk_y * 1e12f << "ps\n";
      check(std::abs(trial_slk_a - comm_slk_a) < 2e-12f,
            "local trial input pin slack must closely match full OpenSTA");
      check(std::abs(trial_slk_y - comm_slk_y) < 2e-12f,
            "local trial output pin slack must closely match full OpenSTA");
      check(arr_inc < arr_pre - 5e-12f,
            "committed paused-EventBus upsize must reduce arrival without manual markDirty");
      tv.syncFromAuthoritativeSta();
      const float arr_full = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(arr_inc - arr_full) < 1e-13f,
            "post-paused-commit incremental arrival must match full OpenSTA sync");
      check(dv.replaceMaster(u_b1, m_b1), "restore BUFX1 failed");
      tv.updateIncremental();
    }

    // A structural edit to a sequential launch net evaluated with kLocalProjection
    // uses the exact sequential launch delta path (no fb_seq_macro fallback) and
    // agrees with explicit kFullIncremental under both ideal and propagated clocks.
    {
      const auto qnet = dv.findNet("u_core/n1");
      const auto load = dv.findInstPin(u_b1, "A");
      const auto before = tv.globalMetricsDetailed();
      const float arrival_before = tv.pinArrival(ff2_d, ieco::CornerMode::kLate,
                                                  ieco::RiseFall::kRise);
      for (bool propagate : {false, true}) {
        tv.setPropagatedClock(propagate);
        const auto baseline = tv.globalMetricsDetailed();
        const auto baseline_arrival =
            tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        {
          const uint64_t fb_seq_before = tv.trialEvalStats().fb_seq_macro;
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          const auto ff1 = dv.findInst("u_core/u_ff1");
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ff1, 1));
          const auto ins = dv.insertBuffer(qnet, std::span<const ieco::PinId>(&load, 1), m_b1);
          check(ins.ok(), "sequential structural trial insertion failed");
          tv.markDirtyNet(qnet);
          tv.markDirtyNet(ins.output_net);
          const auto normal = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          check(normal.valid && tv.trialEvalStats().fb_seq_macro == fb_seq_before,
                "rewiring CK-to-Q launch fanout must not fall back with fb_seq_macro");
          if (!propagate) {
            check(normal.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                  "rewiring CK-to-Q launch fanout under ideal clock must stay kLocalProjection");
          }
          const auto reference = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(std::abs(normal.metrics.setup_wns - reference.metrics.setup_wns) < 3e-12f &&
                    std::abs(normal.metrics.hold_wns - reference.metrics.hold_wns) < 3e-12f,
                "sequential launch local projection must agree with explicit full trial");
          tx.rollback();
        }
        const auto restored = tv.globalMetricsDetailed();
        check(std::abs(restored.metrics.setup_wns - baseline.metrics.setup_wns) < 1e-13f &&
                  std::abs(restored.metrics.hold_wns - baseline.metrics.hold_wns) < 1e-13f &&
                  std::abs(tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                           baseline_arrival) < 1e-13f,
              "sequential launch trial rollback must preserve timing");
      }
      tv.setPropagatedClock(false);
      check(std::abs(tv.globalMetrics().setup_wns - before.metrics.setup_wns) < 1e-13f &&
                std::abs(tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                         arrival_before) < 1e-13f,
            "restoring clock mode after launch test must preserve the original timing");
    }

    // TrialEvalStats & TrialScope::lastActualAccuracy telemetry contract
    {
      tv.updateIncremental();
      tv.resetTrialEvalStats();
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b2), "stats trial #1 replaceMaster");
        (void)scope.evaluateTrial();
        check(scope.lastActualAccuracy() == ieco::TrialAccuracy::kLocalProjection,
              "stats trial #1 must stay kLocalProjection");
        tx.rollback();
      }
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b2), "stats trial #2 replaceMaster");
        (void)scope.evaluateTrial();
        check(scope.lastActualAccuracy() == ieco::TrialAccuracy::kLocalProjection,
              "stats trial #2 must stay kLocalProjection");
        tx.rollback();
      }
      const auto st_local = tv.trialEvalStats();
      check(st_local.local_trials == 2u && st_local.explicit_full_trials == 0u &&
                st_local.fallback_full_trials == 0u && st_local.begin_scope_syncs == 0u &&
                st_local.drv_full_rebuilds == 0u,
            "consecutive rolled-back local trials must have 0 full trials, 0 scope syncs, 0 DRV rebuilds");
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b2), "stats trial #3 replaceMaster");
        const auto full_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
        check(full_r.actual_accuracy == ieco::TrialAccuracy::kFullIncremental &&
                  scope.lastActualAccuracy() == ieco::TrialAccuracy::kFullIncremental,
              "explicit full trial must report kFullIncremental");
        tx.rollback();
      }
      const auto st_full = tv.trialEvalStats();
      check(st_full.local_trials == 2u && st_full.explicit_full_trials == 1u &&
                st_full.fallback_full_trials == 0u,
            "explicit full trial must increment explicit_full_trials only");
      tv.updateIncremental();
      const auto st_sync = tv.trialEvalStats();
      check(st_sync.full_sync_updates == st_full.full_sync_updates + 1u,
            "updateIncremental must increment full_sync_updates");
    }

    // Structural insertBuffer inside paused-EventBus TrialScope: rollback then commit
    {
      const float arr_pre = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        const ieco::PinId loads[1] = {inv1_a};
        const auto ins = dv.insertBuffer(n2, loads, m_b1);
        check(ins.ok(), "paused trial insertBuffer failed");
        tv.markDirtyNet(n2);
        tv.markDirtyNet(ins.output_net);
        const auto tm = scope.evaluateTrial();
        check(tm.setup_wns < base_m.setup_wns - 10e-12f,
              "inserting extra buffer on zero-wire net must worsen setup WNS in trial");
        tx.rollback();
      }
      const float arr_after_rb = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(arr_after_rb - arr_pre) < 1e-13f,
            "paused structural insertBuffer rollback must leave zero drift");

      // Now commit insertBuffer and verify incremental == full
      ieco::InstId inserted_buf = ieco::kInvalidId;
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        const ieco::PinId loads[1] = {inv1_a};
        const auto ins = dv.insertBuffer(n2, loads, m_b1);
        check(ins.ok(), "paused commit insertBuffer failed");
        inserted_buf = ins.buffer;
        tv.markDirtyNet(n2);
        tv.markDirtyNet(ins.output_net);
        (void)scope.evaluateTrial();
        tx.commit();
      }
      const float arr_inc = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(arr_inc > arr_pre + 20e-12f, "committed insertBuffer must increase arrival");
      tv.syncFromAuthoritativeSta();
      const float arr_full = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(arr_inc - arr_full) < 1e-13f,
            "committed insertBuffer incremental must match full OpenSTA");
      check(dv.removeBuffer(inserted_buf), "removeBuffer cleanup failed");
      tv.updateIncremental();

      // Structural removeBuffer (soft-delete) inside paused-EventBus TrialScope:
      // verify local eval sees exact arrival/slack speedup on inv1/A, rollback preserves u_b1's
      // Vertex/Search paths AND findPathEnds() cleanly, and a subsequent commit matches full STA!
      const ieco::PinId b1_y = dv.findInstPin(u_b1, "Y");
      const float slk_b1_pre = tv.pinWorstSlack(b1_y, ieco::CornerMode::kLate);
      const float slk_inv1_pre = tv.pinWorstSlack(inv1_a, ieco::CornerMode::kLate);
      const float slk_ff2_pre = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
      float trial_inv1_slk = 0.0f;
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.removeBuffer(u_b1), "paused trial removeBuffer failed");
        tv.markDirtyNet(dv.findNet("u_core/n1"));
        const auto tm = scope.evaluateTrial();
        trial_inv1_slk = tv.pinWorstSlack(inv1_a, ieco::CornerMode::kLate);
        check(tm.setup_wns >= base_m.setup_wns - 1e-13f,
              "removing buffer u_b1 must not worsen setup WNS in local structural trial");
        check(trial_inv1_slk > slk_inv1_pre + 15e-12f,
              "removing buffer u_b1 must improve inv1/A slack by >15ps in local structural trial");
        tx.rollback();
      }
      const float slk_b1_rb = tv.pinWorstSlack(b1_y, ieco::CornerMode::kLate);
      const float slk_inv1_rb = tv.pinWorstSlack(inv1_a, ieco::CornerMode::kLate);
      const float slk_ff2_rb = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
      check(std::abs(slk_b1_rb - slk_b1_pre) < 1e-13f,
            "soft-delete removeBuffer rollback must preserve u_b1 slack exactly");
      check(std::abs(slk_inv1_rb - slk_inv1_pre) < 1e-13f,
            "soft-delete removeBuffer rollback must preserve inv1/A slack exactly");
      check(std::abs(slk_ff2_rb - slk_ff2_pre) < 1e-13f,
            "soft-delete removeBuffer rollback must preserve endpoint slack exactly");
      const auto ends_after_rb = tv.findPathEnds(ieco::CornerMode::kLate, 4);
      check(!ends_after_rb.empty() && ends_after_rb.front().path_pins.size() >= 6,
            "findPathEnds after structural rollback must reconstruct full path_pins");

      // 6b. Single-output pin-name remap (Y <-> Z, e.g. NOR4BX1P4/Z <-> NOR4BX4/Y):
      // verify equivMasters on BOTH OpenSTA and iSTA, masterMaxCap/predictCellArc fallback,
      // masterOutputFunction non-fallback on PG pins, TrialScope rollback, and committed swap!
      const ieco::MasterId m_b1z = dv.findMaster("BUFX1Z");
      check(m_b1z != ieco::kInvalidId, "BUFX1Z master missing");
      const auto eq_opensta = tv.equivMasters(m_b1z);
      check(std::find(eq_opensta.begin(), eq_opensta.end(), m_b2) != eq_opensta.end(),
            "OpenSTA equivMasters(BUFX1Z/Z) must contain BUFX2/Y");
      const ieco::MasterId m_b1z_ista = sess_ista.design().findMaster("BUFX1Z");
      const ieco::MasterId m_b2_ista = sess_ista.design().findMaster("BUFX2");
      const auto eq_ista = sess_ista.timing().equivMasters(m_b1z_ista);
      check(std::find(eq_ista.begin(), eq_ista.end(), m_b2_ista) != eq_ista.end(),
            "iSTA equivMasters(BUFX1Z/Z) must contain BUFX2/Y");
      check(std::abs(tv.masterMaxCap(m_b2, "Z") - 0.250e-12f) < 1e-15f,
            "OpenSTA masterMaxCap(BUFX2, Z) must fall back to unique output Y");
      check(std::abs(sess_ista.timing().masterMaxCap(m_b2_ista, "Z") - 0.250e-12f) < 1e-15f,
            "iSTA masterMaxCap(BUFX2, Z) must fall back to unique output Y");
      const auto pred_z2y = tv.predictCellArc(m_b2, "A", "Z", 0.010e-12f, 20e-12f,
                                              ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(pred_z2y.valid && pred_z2y.delay_s > 0.0f,
            "OpenSTA predictCellArc(BUFX2, A, Z) must fall back to unique output Y");
      const auto pred_z2y_ista = sess_ista.timing().predictCellArc(
          m_b2_ista, "A", "Z", 0.010e-12f, 20e-12f, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(pred_z2y_ista.valid && pred_z2y_ista.delay_s > 0.0f,
            "iSTA predictCellArc(BUFX2, A, Z) must fall back to unique output Y");
      check(tv.masterOutputFunction(m_b2, "VDD").empty(),
            "OpenSTA masterOutputFunction(BUFX2, VDD) must remain empty");
      check(sess_ista.timing().masterOutputFunction(m_b2_ista, "VDD").empty(),
            "iSTA masterOutputFunction(BUFX2, VDD) must remain empty");

      const float arr_before_z = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float arr_inv1_before_z =
          tv.pinArrival(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      const float slk_inv1_before_z = tv.pinWorstSlack(inv1_a, ieco::CornerMode::kLate);
      {
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b1z), "replaceMaster BUFX1/Y -> BUFX1Z/Z failed");
        check(dv.pinTermName(b1_y) == "Z", "remapped output pin must now be named Z");
        check(dv.pinNet(b1_y) == n2, "remapped output pin must preserve net connectivity");
        const auto tm_z = scope.evaluateTrial();
        const float arr_inv1_z =
            tv.pinArrival(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        const float slk_inv1_z = tv.pinWorstSlack(inv1_a, ieco::CornerMode::kLate);
        check(arr_inv1_z > arr_inv1_before_z + 20e-12f,
              "swapping to slower BUFX1Z/Z must increase local fanout inv1/A arrival");
        check(slk_inv1_z < slk_inv1_before_z - 20e-12f,
              "swapping to slower BUFX1Z/Z must worsen local fanout inv1/A slack");
        check(tm_z.setup_wns < base_m.setup_wns - 20e-12f,
              "swapping to slower BUFX1Z/Z must worsen trial setup WNS");
        tx.rollback();
      }
      check(dv.instMaster(u_b1) == m_b1 && dv.pinTermName(b1_y) == "Y",
            "rollback from BUFX1Z/Z must restore BUFX1 and pin term name Y");
      const float arr_after_z_rb = tv.pinArrival(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(arr_after_z_rb - arr_inv1_before_z) < 1e-13f,
            "rollback from BUFX1Z/Z must restore exact inv1/A arrival");

      // Commit BUFX1/Y -> BUFX1Z/Z -> BUFX2/Y -> BUFX1/Y and verify full STA agreement!
      check(dv.replaceMaster(u_b1, m_b1z), "commit replaceMaster BUFX1 -> BUFX1Z failed");
      tv.updateIncremental();
      const float arr_z_inc = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      tv.syncFromAuthoritativeSta();
      const float arr_z_full = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::abs(arr_z_inc - arr_z_full) < 1e-13f && arr_z_inc > arr_before_z + 20e-12f,
            "committed BUFX1Z/Z incremental arrival must match full OpenSTA");
      check(dv.replaceMaster(u_b1, m_b2), "commit replaceMaster BUFX1Z/Z -> BUFX2/Y failed");
      check(dv.pinTermName(b1_y) == "Y", "upsized BUFX2 output pin must be restored to Y");
      tv.updateIncremental();
      const float arr_b2_inc = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(arr_b2_inc < arr_before_z - 5e-12f,
            "upsizing BUFX1Z/Z -> BUFX2/Y must speed up path past BUFX1 baseline");
      check(dv.replaceMaster(u_b1, m_b1), "restore BUFX1 after Y<->Z test failed");
      tv.updateIncremental();

      // Unlike a same-port resize, Y <-> Z recreates every OpenSTA pin.
      // Compare incremental timing to explicitly reinstalling both RC trees.
      for (const char* calculator : {"dmp_ceff_elmore", "arnoldi"}) {
        auto cfg = ocfg;
        cfg.delay_calc = calculator;
        check(tv.attachFromOpenSta(cfg), "attach calculator for RC remap");
        auto install = [&] {
          tv.setNetRcTree(heavy_rc);
          tv.setNetRcTreeForCorner(ieco::CornerMode::kEarly, light_rc);
          tv.updateIncremental();
        };
        auto arrivals = [&] {
          return std::pair{tv.pinArrival(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise),
                           tv.pinArrival(inv1_a, ieco::CornerMode::kEarly, ieco::RiseFall::kRise)};
        };
        auto verify = [&](auto measured, auto expected) {
          std::cout << "[RC remap] " << calculator << " late ps=" << measured.first * 1e12f
                    << "/" << expected.first * 1e12f << " early ps=" << measured.second * 1e12f
                    << "/" << expected.second * 1e12f << "\n";
          check(std::abs(measured.first - expected.first) < 1e-14f &&
                    std::abs(measured.second - expected.second) < 1e-14f,
                "output remap must retain per-corner distributed parasitics");
        };
        install();
        const auto before = arrivals();
        check(dv.replaceMaster(u_b1, m_b1z), "remap loaded Y to Z");
        tv.updateIncremental();
        const auto remapped = arrivals();
        install();
        verify(remapped, arrivals());
        {
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, {&u_b1, 1});
          check(dv.replaceMaster(u_b1, m_b1), "trial remap loaded Z to Y");
          (void)scope.evaluateTrial();
          verify(arrivals(), before);
          tx.rollback();
        }
        verify(arrivals(), remapped);
        check(dv.replaceMaster(u_b1, m_b1), "restore loaded Y");
        tv.updateIncremental();
        verify(arrivals(), before);

        auto incoming = heavy_rc;
        incoming.net = dv.findNet("u_core/n1");
        incoming.node_pins = {dv.findInstPin(dv.findInst("u_core/u_ff1"), "Q"),
                              ieco::kInvalidId, dv.findInstPin(u_b1, "A")};
        tv.setNetRcTree(incoming);
        tv.updateIncremental();
        check(dv.replaceMaster(u_b1, m_b1z), "remap both loaded nets");
        tv.updateIncremental();
        const auto both = arrivals();
        tv.setNetRcTree(incoming);
        install();
        verify(both, arrivals());
        check(both.first > remapped.first + 10e-12f, "remap must preserve input interconnect delay");
        check(dv.replaceMaster(u_b1, m_b1), "restore after two-net remap");
        tv.updateIncremental();
      }
      check(tv.attachFromOpenSta(ocfg), "restore after RC remap");
    }

    // 7. Industrial SDC exceptions (OpenSTA native superpowers!)
    {
      // 7a. set_false_path -from u_core/u_ff1/CK -to u_core/u_ff2/D
      ieco::OpenStaAttachConfig fp_cfg = ocfg;
      fp_cfg.sdc_path = sdc_fp.string();
      check(tv.attachFromOpenSta(fp_cfg), "attachFromOpenSta(false_path) failed");
      const float fp_slk = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
      check(!std::isfinite(fp_slk) || fp_slk > 1e10f,
            "set_false_path must unconstrain u_core/u_ff2/D");

      // 7b. set_multicycle_path -setup 2 -> required time increases by +250ps
      ieco::OpenStaAttachConfig mcp_cfg = ocfg;
      mcp_cfg.sdc_path = sdc_mcp.string();
      check(tv.attachFromOpenSta(mcp_cfg), "attachFromOpenSta(multicycle) failed");
      const float mcp_slk = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
      check(std::abs((mcp_slk - slk_opensta) - 250e-12f) < 5e-12f,
            "set_multicycle_path -setup 2 must add exactly +1 clock period (+250ps) to slack");

      // 8. collectTaggedChecks & pinFanoutLoad verification
      const ieco::TaggedSnapshot tsnap = tv.collectTaggedChecks({}, /*include_all_endpoints=*/true);
      check(tsnap.complete && tsnap.has_late && tsnap.has_early,
            "collectTaggedChecks must report complete=true with late & early scenes");
      bool saw_ff2_setup = false;
      bool saw_ff2_hold = false;
      for (const auto& tc : tsnap.entries) {
        if (tc.pin == ff2_d && tc.coverage == ieco::CheckCoverage::kFinite) {
          if (tc.corner == ieco::CornerMode::kLate) {
            saw_ff2_setup = true;
            check(tc.period_s > 0.0, "tagged setup check must carry positive capture clock period");
            check(tc.exception_key == "mcp", "multicycle path must be tagged exception_key=mcp");
          } else {
            saw_ff2_hold = true;
          }
        }
      }
      check(saw_ff2_setup && saw_ff2_hold,
            "collectTaggedChecks must export both setup & hold tagged checks for ff2_d");
      const float fload = tv.pinFanoutLoad(ff2_d);
      check(std::isfinite(fload) && fload >= 0.0f, "pinFanoutLoad must return valid non-negative float");

      // 8b. Negative checks: dead/invalid pin -> unresolved & complete=false;
      //     single-corner attach -> has_early=false (never aliased from late scene).
      {
        const ieco::PinId bad_pin = 999999u;
        const ieco::TaggedSnapshot bad_snap =
            tv.collectTaggedChecks(std::span<const ieco::PinId>(&bad_pin, 1), false);
        check(!bad_snap.complete && !bad_snap.unresolved.empty(),
              "dead/invalid requested pin must populate unresolved and set complete=false");

        ieco::OpenStaAttachConfig single_cfg = ocfg;
        single_cfg.min_lib_paths.clear();
        check(tv.attachFromOpenSta(single_cfg), "single-corner OpenSTA attach failed");
        const ieco::TaggedSnapshot sc_snap = tv.collectTaggedChecks({}, true);
        check(sc_snap.has_late && !sc_snap.has_early,
              "single-corner OpenSTA must report has_early=false");
      }
    }

    // Two input-delay tags on the same pin and transition. The later
    // arrival has an extra cycle. Subtracting separate extrema invents a
    // violation on both setup and hold.
    {
      const auto mixed_sdc = work_dir / "mixed.sdc";
      writeText(mixed_sdc, R"SDC(
create_clock -name core_clk -period 250 [get_ports clk]
create_clock -name virtual_io -period 250
set_clock_latency 70 [get_clocks virtual_io]
set_input_delay -clock core_clk 20 [get_ports {din[*]}]
set_input_delay -clock virtual_io -add_delay 120 [get_ports {din[*]}]
set_multicycle_path -setup 2 -from [get_clocks virtual_io] -to [get_clocks core_clk]
set_input_transition 20 [get_ports {din[*]}]
)SDC");
      const auto ff1_d = dv.findInstPin(dv.findInst("u_core/u_ff1"), "D");
      const auto late = ieco::CornerMode::kLate;
      const auto early = ieco::CornerMode::kEarly;
      const auto rise = ieco::RiseFall::kRise;
      auto cfg = ocfg;
      cfg.sdc_path = mixed_sdc.string();
      cfg.propagate_all_clocks = true;
      check(tv.attachFromOpenSta(cfg), "mixed clock attach failed");
      const float late_slack = tv.pinSlack(ff1_d, late, rise);
      const float early_slack = tv.pinSlack(ff1_d, early, rise);
      const float latest = tv.pinArrival(ff1_d, late, rise);
      const float tightest = tv.pinRequired(ff1_d, late, rise);
      std::cout << "[TAGS] arr=" << latest * 1e12 << " req=" << tightest * 1e12
                << " setup=" << late_slack * 1e12 << " hold=" << early_slack * 1e12 << "\n";
      check(std::abs(latest - 190e-12f) < 1e-13f, "virtual clock lost its network latency");
      check(late_slack > tightest - latest + 100e-12f, "fixture must exercise incompatible tags");
      const float worst = tv.pinWorstSlack(ff1_d, late);
      tv.updateIncremental();
      auto verify = [&]() {
        check(std::abs(tv.pinSlack(ff1_d, late, rise) - late_slack) < 1e-14f &&
                  std::abs(tv.pinSlack(ff1_d, early, rise) - early_slack) < 1e-14f,
              "cached pin slack must match the per-tag STA query in both corners");
        const auto path = tv.pinWorstPathTiming(ff1_d, late);
        check(std::abs(tv.pinWorstSlack(ff1_d, late) - worst) < 1e-14f &&
                  std::abs(path.required_s - path.arrival_s - worst) < 1e-14f &&
                  std::abs(path.arrival_s - 20e-12f) < 1e-14f,
              "cone timing must come from one worst-slack path");
        const auto hold = tv.pinWorstPathTiming(ff1_d, early);
        check(std::abs(hold.arrival_s - hold.required_s - tv.pinWorstSlack(ff1_d, early)) < 1e-14f,
              "hold slack must use the matched arrival minus required time");
      };
      verify();
      for (bool propagated : {false, true}) {
        tv.setPropagatedClock(propagated);
        tv.updateIncremental();
        check(std::abs(tv.pinArrival(ff1_d, late, rise) - latest) < 1e-14f,
              "clock propagation must preserve the virtual clock latency");
        verify();
      }
      {
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope trial(tv, {&u_b1, 1});
        check(dv.replaceMaster(u_b1, m_b2), "unrelated trial failed");
        (void) trial.evaluateTrial();
        verify();
        tx.rollback();
      }
      verify();

      auto separate = ocfg;
      separate.min_sdc_path = mixed_sdc.string();
      separate.propagate_all_clocks = true;
      check(tv.attachFromOpenSta(separate), "independent hold SDC attach failed");
      tv.updateIncremental();
      check(std::abs(tv.pinArrival(ff1_d, late, rise) - 10e-12f) < 1e-14f &&
                std::abs(tv.pinSlack(ff1_d, early, rise) - early_slack) < 1e-14f,
            "hold constraints must not replace setup constraints");
      separate.min_lib_paths.clear();
      check(!tv.attachFromOpenSta(separate), "independent SDC must require a hold corner");
    }

    // Regression tests for incremental trial acceleration:
    //  (a) multi-tag local projection stays local and matches full OpenSTA,
    //  (b) sequential CK->Q structural trial matches full OpenSTA (both hold-slack & hold-tight),
    //  (c) speculative DRV creation and rollback restore drv_count cleanly.
    {
      // (a) Multi-tag local projection under two clocks + multicycle exception.
      const auto multitag_sdc = work_dir / "multitag_local.sdc";
      writeText(multitag_sdc, R"SDC(
create_clock -name core_clk -period 250 [get_ports clk]
create_clock -name alt_clk -period 300 -add [get_ports clk]
set_input_delay -clock core_clk 10 [get_ports {din[*]}]
set_input_transition 20 [get_ports {din[*]}]
set_output_delay -clock core_clk 15 [get_ports {dout[*]}]
set_load 0.010 [get_ports {dout[*]}]
set_multicycle_path -setup 2 -from [get_clocks alt_clk] -to [get_clocks core_clk]
)SDC");
      auto mt_cfg = ocfg;
      mt_cfg.sdc_path = multitag_sdc.string();
      mt_cfg.propagate_all_clocks = true;
      check(tv.attachFromOpenSta(mt_cfg), "multi-tag local trial attach failed");
      tv.updateIncremental();
      const auto mt_base = tv.globalMetrics();
      const auto b1_a = dv.findInstPin(u_b1, "A");
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b2), "multi-tag local trial replaceMaster failed");
        const auto local_res = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
        const float local_slk_a = tv.pinWorstSlack(b1_a, ieco::CornerMode::kLate);
        const float local_slk_y = tv.pinWorstSlack(b1_y, ieco::CornerMode::kLate);
        check(local_res.valid && local_res.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
              "multi-tag combinational resize must stay on kLocalProjection");
        const auto full_res = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
        const float full_slk_a = tv.pinWorstSlack(b1_a, ieco::CornerMode::kLate);
        const float full_slk_y = tv.pinWorstSlack(b1_y, ieco::CornerMode::kLate);
        std::cout << "[MULTI-TAG] upsize local wns=(" << local_res.metrics.setup_wns * 1e12f << ","
                  << local_res.metrics.hold_wns * 1e12f << ") full wns=("
                  << full_res.metrics.setup_wns * 1e12f << "," << full_res.metrics.hold_wns * 1e12f
                  << ") | slk_a=" << local_slk_a * 1e12f << "/" << full_slk_a * 1e12f
                  << " slk_y=" << local_slk_y * 1e12f << "/" << full_slk_y * 1e12f << "\n";
        check(local_res.metrics.setup_wns <= full_res.metrics.setup_wns + 1e-13f &&
                  std::abs(local_res.metrics.hold_wns - full_res.metrics.hold_wns) < 2e-12f &&
                  std::abs(local_slk_a - full_slk_a) < 2e-12f &&
                  std::abs(local_slk_y - full_slk_y) < 2e-12f &&
                  local_slk_y > mt_base.setup_wns + 5e-12f,
              "multi-tag local projection upsize must match full OpenSTA on pin slacks and hold WNS");
        tx.rollback();
      }
      {
        check(dv.replaceMaster(u_b1, m_b2), "prepare BUFX2 for multi-tag downsize failed");
        tv.updateIncremental();
        const auto mt_fast_base = tv.globalMetrics();
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
          check(dv.replaceMaster(u_b1, m_b1), "multi-tag local trial downsize failed");
          const auto local_res = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          check(local_res.valid && local_res.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                "multi-tag combinational downsize must stay on kLocalProjection");
          const auto full_res = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(std::abs(local_res.metrics.setup_wns - full_res.metrics.setup_wns) < 2e-12f &&
                    local_res.metrics.setup_wns < mt_fast_base.setup_wns - 10e-12f,
                "multi-tag local projection downsize must accurately reflect degraded setup WNS");
          tx.rollback();
        }
        check(dv.replaceMaster(u_b1, m_b1), "restore BUFX1 after multi-tag downsize failed");
        tv.updateIncremental();
      }
      const auto mt_after = tv.globalMetrics();
      check(std::abs(mt_after.setup_wns - mt_base.setup_wns) < 1e-13f &&
                std::abs(mt_after.hold_wns - mt_base.hold_wns) < 1e-13f,
            "multi-tag local trial rollback must preserve baseline metrics");

      // (b) Sequential CK->Q structural trial via evaluateTrial() (hold-slack & hold-tight)
      const auto qnet = dv.findNet("u_core/n1");
      const auto b1_in = b1_a;
      const auto ff1 = dv.findInst("u_core/u_ff1");
      for (bool hold_tight : {false, true}) {
        const auto seq_sdc = work_dir / (hold_tight ? "seq_hold_tight.sdc" : "seq_hold_loose.sdc");
        std::string sdc_txt = kSdcBase;
        if (hold_tight) {
          sdc_txt += "set_clock_uncertainty -hold 120.0 [get_clocks core_clk]\n";
        }
        writeText(seq_sdc, sdc_txt);
        auto scfg = ocfg;
        scfg.sdc_path = seq_sdc.string();
        scfg.propagate_all_clocks = true;
        check(tv.attachFromOpenSta(scfg), "seq CK->Q trial attach failed");
        tv.updateIncremental();
        tv.resetTrialEvalStats();
        const auto seq_base = tv.globalMetrics();
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ff1, 1));
          const auto ins = dv.insertBuffer(qnet, std::span<const ieco::PinId>(&b1_in, 1), m_b1);
          check(ins.ok(), "seq CK->Q trial insertBuffer failed");
          tv.markDirtyNet(qnet);
          tv.markDirtyNet(ins.output_net);
          const auto fast_m = scope.evaluateTrial();
          const auto fast_acc = scope.lastActualAccuracy();
          const auto full_m = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          const float tol = hold_tight ? 1e-13f : 3e-12f;
          check(fast_acc == (hold_tight ? ieco::TrialAccuracy::kFullIncremental
                                        : ieco::TrialAccuracy::kLocalProjection),
                hold_tight
                    ? "hold-tight propagated-clock seq CK->Q trial must fall back to full OpenSTA"
                    : "hold-slack propagated-clock seq CK->Q trial must stay on kLocalProjection");
          check(std::abs(fast_m.setup_wns - full_m.metrics.setup_wns) < tol &&
                    std::abs(fast_m.hold_wns - full_m.metrics.hold_wns) < tol,
                hold_tight
                    ? "hold-tight sequential CK->Q trial must fall back and match full OpenSTA exactly"
                    : "hold-slack sequential CK->Q delta-launch trial must match full OpenSTA");
          tx.rollback();
        }
        const auto seq_st = tv.trialEvalStats();
        if (hold_tight) {
          check(seq_st.fallback_full_trials == 1u && seq_st.fb_seq_hold == 1u,
                "hold-tight propagated-clock seq CK->Q fallback must attribute to fb_seq_hold");
        } else {
          check(seq_st.local_trials == 1u && seq_st.fallback_full_trials == 0u &&
                    seq_st.fb_seq_hold == 0u,
                "hold-slack propagated-clock seq CK->Q trial must not hit fb_seq_hold");
        }
        const auto seq_after = tv.globalMetrics();
        check(std::abs(seq_after.setup_wns - seq_base.setup_wns) < 1e-13f &&
                  std::abs(seq_after.hold_wns - seq_base.hold_wns) < 1e-13f,
              "seq CK->Q trial rollback must leave zero timing drift");
      }

      // (b-2) Pre-CTS ideal-clock (propagate_all_clocks=false) hold-tight sequential CK->Q
      //       structural trials must stay on kLocalProjection with zero fb_seq_hold fallbacks
      //       and zero begin_scope_syncs across consecutive rolled-back trials!
      {
        const auto seq_tight_sdc = work_dir / "seq_hold_tight.sdc";
        auto prects_cfg = ocfg;
        prects_cfg.sdc_path = seq_tight_sdc.string();
        prects_cfg.propagate_all_clocks = false;
        check(tv.attachFromOpenSta(prects_cfg), "pre-CTS hold-tight seq CK->Q attach failed");
        tv.updateIncremental();
        tv.resetTrialEvalStats();
        const auto prects_base = tv.globalMetrics();
        check(prects_base.hold_wns < -10e-12f,
              "pre-CTS hold-tight fixture must have negative baseline hold WNS");
        for (int iter = 0; iter < 2; ++iter) {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ff1, 1));
          const auto ins = dv.insertBuffer(qnet, std::span<const ieco::PinId>(&b1_in, 1), m_b1);
          check(ins.ok(), "pre-CTS seq CK->Q trial insertBuffer failed");
          tv.markDirtyNet(qnet);
          tv.markDirtyNet(ins.output_net);
          const auto fast_m = scope.evaluateTrial();
          check(scope.lastActualAccuracy() == ieco::TrialAccuracy::kLocalProjection,
                "pre-CTS ideal-clock seq CK->Q trial must stay on kLocalProjection");
          if (iter == 1) {
            // Verify accuracy against full OpenSTA on the second trial (after clean local rollback).
            const auto full_m = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            check(std::abs(fast_m.setup_wns - full_m.metrics.setup_wns) < 3e-12f &&
                      std::abs(fast_m.hold_wns - full_m.metrics.hold_wns) < 3e-12f,
                  "pre-CTS local seq CK->Q projection must match full OpenSTA");
          }
          tx.rollback();
        }
        const auto prects_st = tv.trialEvalStats();
        check(prects_st.local_trials == 2u && prects_st.fallback_full_trials == 0u &&
                  prects_st.fb_seq_hold == 0u && prects_st.begin_scope_syncs == 0u,
              "pre-CTS hold-tight seq CK->Q trials must avoid fb_seq_hold and scope_syncs");
        const auto prects_after = tv.globalMetrics();
        check(std::abs(prects_after.setup_wns - prects_base.setup_wns) < 1e-13f &&
                  std::abs(prects_after.hold_wns - prects_base.hold_wns) < 1e-13f,
              "pre-CTS seq CK->Q local rollback must leave zero timing drift");
      }

      // (c) Speculative DRV creation inside TrialScope must reflect and roll back cleanly
      check(tv.attachFromOpenSta(ocfg), "DRV trial re-attach failed");
      tv.setNetRcTree(heavy_rc);
      tv.updateIncremental();
      const auto drv_base = tv.globalMetrics();
      const auto drvTotal = [](const ieco::TimingMetrics& m) {
        return m.cap_violations + m.slew_violations + m.fanout_violations;
      };
      const auto m_b1z = dv.findMaster("BUFX1Z");
      check(m_b1z != ieco::kInvalidId, "missing BUFX1Z master for DRV trial test");
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
        check(dv.replaceMaster(u_b1, m_b1z), "replaceMaster BUFX1Z failed");
        const auto drv_trial = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
        check(drv_trial.valid && drvTotal(drv_trial.metrics) > drvTotal(drv_base),
              "speculative downsize onto heavy RC must increase trial DRV count");
        tx.rollback();
      }
      const auto drv_after = tv.globalMetrics();
      check(drv_after.cap_violations == drv_base.cap_violations &&
                drv_after.slew_violations == drv_base.slew_violations &&
                drv_after.fanout_violations == drv_base.fanout_violations &&
                std::abs(drv_after.setup_wns - drv_base.setup_wns) < 1e-13f,
            "DRV trial rollback must restore exact baseline DRV counts and setup_wns");
      tv.clearNetParasitics(n2);
      tv.updateIncremental();

      // (c-bis) Bit-exact parity for fast snapshot rollback with non-empty saved_rc, pre-eval
      //      pruned RC rollback, committed deferred RC invalidation, targeted endpoint check-edge
      //      delay updates (seq_check_endpoint_pins without full findDelays(-1)), and propagated
      //      OCV/CRPR multi-trial scratch reuse!
      {
        check(tv.attachFromOpenSta(ocfg), "fast-rc-rollback parity attach failed");
        tv.setNetRcTree(heavy_rc);
        tv.updateIncremental();

        ieco::NetRcTree trial_rc = heavy_rc;
        for (auto& seg : trial_rc.segments) {
          seg.resistance_ohm *= 0.45;
          seg.capacitance_f *= 0.50;
        }
        for (auto& c : trial_rc.node_cap_f) c *= 0.50;

        const auto snap_base = tv.globalMetrics();
        const float base_slew_inv1 = tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        const float base_cap_n2 = tv.netTotalCap(n2, ieco::CornerMode::kLate);
        const float base_elmore_inv1 = tv.elmoreDelay(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        const float base_arr_ff2 = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);

        // 1) Multiple rejected equiv-swap + RC-update trials + pre-eval pruned RC trials
        for (int cyc = 0; cyc < 5; ++cyc) {
          // Pre-eval pruned RC trial (no evaluateTrial)
          {
            ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
            ieco::EcoTransaction tx(dv);
            ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
            tv.setNetRcTree(trial_rc);
            tx.rollback();
          }
          check(std::abs(tv.netTotalCap(n2, ieco::CornerMode::kLate) - base_cap_n2) <= 1e-18f,
                "pre-eval pruned RC rollback must restore netTotalCap bit-exact");

          // Evaluated equiv-swap + non-empty saved_rc fast snapshot rollback
          {
            ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
            ieco::EcoTransaction tx(dv);
            ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
            check(dv.replaceMaster(u_b1, m_b2), "fast-rc trial replaceMaster failed");
            tv.setNetRcTree(trial_rc);
            const auto loc = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(loc.valid && loc.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                  "equiv-swap + saved_rc trial must stay on kLocalProjection");
            check(tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise) <
                      base_slew_inv1 - 5e-12f,
                  "trial RC + upsize must improve load slew during trial");
            tx.rollback();
          }
          const auto rb_m = tv.globalMetrics();
          const float rb_slew = tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          const float rb_cap = tv.netTotalCap(n2, ieco::CornerMode::kLate);
          const float rb_elmore = tv.elmoreDelay(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          const float rb_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          check(std::abs(rb_m.setup_wns - snap_base.setup_wns) <= 1e-15f &&
                    std::abs(rb_m.setup_tns - snap_base.setup_tns) <= 1e-15f &&
                    std::abs(rb_m.hold_wns - snap_base.hold_wns) <= 1e-15f &&
                    std::abs(rb_m.hold_tns - snap_base.hold_tns) <= 1e-15f &&
                    rb_m.slew_violations == snap_base.slew_violations &&
                    rb_m.cap_violations == snap_base.cap_violations &&
                    rb_m.fanout_violations == snap_base.fanout_violations &&
                    std::abs(rb_slew - base_slew_inv1) <= 1e-15f &&
                    std::abs(rb_cap - base_cap_n2) <= 1e-18f &&
                    std::abs(rb_elmore - base_elmore_inv1) <= 1e-15f &&
                    std::abs(rb_arr - base_arr_ff2) <= 1e-15f,
                "fast snapshot rollback with non-empty saved_rc must restore all metrics bit-exact");
        }
        // Verify authoritative full recompute matches rolled-back state bit-exact
        tv.syncFromAuthoritativeSta();
        const auto auth_rb = tv.globalMetrics();
        check(std::abs(auth_rb.setup_wns - snap_base.setup_wns) <= 1e-15f &&
                  std::abs(auth_rb.setup_tns - snap_base.setup_tns) <= 1e-15f &&
                  std::abs(auth_rb.hold_wns - snap_base.hold_wns) <= 1e-15f &&
                  std::abs(tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                           base_slew_inv1) <= 1e-15f,
              "authoritative full STA after fast RC rollback must match baseline bit-exact");

        // 2) Committed equiv-swap + RC-update trial must flush deferred RC invalidations cleanly
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b1, 1));
          check(dv.replaceMaster(u_b1, m_b2), "commit-rc trial replaceMaster failed");
          tv.setNetRcTree(trial_rc);
          const auto loc = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          check(loc.valid && loc.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                "commit-rc trial must evaluate on kLocalProjection");
          tx.commit();
        }
        tv.updateIncremental();
        const auto inc_comm = tv.globalMetrics();
        const float inc_comm_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        const float inc_comm_slew = tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        tv.syncFromAuthoritativeSta();
        const auto auth_comm = tv.globalMetrics();
        check(std::abs(inc_comm.setup_wns - auth_comm.setup_wns) <= 1e-15f &&
                  std::abs(inc_comm.setup_tns - auth_comm.setup_tns) <= 1e-15f &&
                  std::abs(inc_comm.hold_wns - auth_comm.hold_wns) <= 1e-15f &&
                  std::abs(inc_comm_arr -
                           tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise)) <= 1e-15f &&
                  std::abs(inc_comm_slew -
                           tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise)) <= 1e-15f,
              "committed equiv-swap + RC trial incremental update must match full STA bit-exact");
        // Restore u_b1 & clear n2 parasitics
        check(dv.replaceMaster(u_b1, m_b1), "restore u_b1 after commit-rc test");
        tv.clearNetParasitics(n2);
        tv.updateIncremental();

        // 3) Slew-changing driver swap feeding sequential endpoint ff2_d (seq_check_endpoint_pins):
        //    targeted check-edge delay update (no sta_->findDelays(-1)) + fast rollback parity!
        const auto ep_base_m = tv.globalMetrics();
        const float ep_base_req_l = tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        const float ep_base_req_e = tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise);
        const float ep_base_slk_l = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
        const float ep_base_slk_e = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kEarly);
        float ep_loc_slk_l = 0.0f, ep_loc_slk_e = 0.0f;
        float ep_full_slk_l = 0.0f, ep_full_slk_e = 0.0f;
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b2, 1));
          check(dv.replaceMaster(u_b2, m_b2), "endpoint driver swap replaceMaster failed");
          const auto loc = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          check(loc.valid && loc.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                "endpoint slew-changing driver swap must stay on kLocalProjection");
          ep_loc_slk_l = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
          ep_loc_slk_e = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kEarly);
          tx.rollback();
        }
        check(std::abs(tv.pinRequired(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                       ep_base_req_l) <= 1e-15f &&
                  std::abs(tv.pinRequired(ff2_d, ieco::CornerMode::kEarly, ieco::RiseFall::kRise) -
                           ep_base_req_e) <= 1e-15f &&
                  std::abs(tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate) - ep_base_slk_l) <= 1e-15f &&
                  std::abs(tv.pinWorstSlack(ff2_d, ieco::CornerMode::kEarly) - ep_base_slk_e) <= 1e-15f &&
                  std::abs(tv.globalMetrics().setup_wns - ep_base_m.setup_wns) <= 1e-15f &&
                  std::abs(tv.globalMetrics().hold_wns - ep_base_m.hold_wns) <= 1e-15f,
              "fast rollback after seq_check_endpoint_pins trial must restore endpoint timing bit-exact");
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_b2, 1));
          check(dv.replaceMaster(u_b2, m_b2), "endpoint driver full check replaceMaster failed");
          const auto full = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(full.valid, "endpoint driver full check must be valid");
          ep_full_slk_l = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
          ep_full_slk_e = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kEarly);
          tx.rollback();
        }
        check(std::abs(ep_loc_slk_l - ep_full_slk_l) <= 1e-14f &&
                  std::abs(ep_loc_slk_e - ep_full_slk_e) <= 1e-14f,
              "targeted check-edge delay update must match full OpenSTA bit-exact on setup & hold");

        // 4) Propagated-clock OCV/CRPR multi-trial accept/reject cycles exercising scratch reuse
        //    and exact ClkInfo* separation!
        const auto crpr_sdc = work_dir / "crpr_ocv_parity.sdc";
        writeText(crpr_sdc, std::string(kSdcBase) +
                                "set_timing_derate -early 0.85\n"
                                "set_timing_derate -late 1.15\n");
        auto crpr_cfg = ocfg;
        crpr_cfg.sdc_path = crpr_sdc.string();
        crpr_cfg.propagate_all_clocks = true;
        check(tv.attachFromOpenSta(crpr_cfg), "CRPR OCV parity attach failed");
        tv.setNetRcTree(heavy_rc);
        tv.updateIncremental();
        const auto crpr_base = tv.globalMetrics();
        const float crpr_base_ff2 = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
        for (int cyc = 0; cyc < 12; ++cyc) {
          const ieco::InstId seed = (cyc % 2 == 0) ? u_b1 : u_b2;
          const ieco::PinId seed_y = dv.findInstPin(seed, "Y");
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&seed, 1));
          check(dv.replaceMaster(seed, m_b2), "CRPR trial replaceMaster failed");
          if (seed == u_b1) tv.setNetRcTree(trial_rc);
          const auto loc = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          check(loc.valid && loc.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                "propagated-clock OCV/CRPR trial must stay on kLocalProjection");
          const float loc_y_slk = tv.pinWorstSlack(seed_y, ieco::CornerMode::kLate);
          const float loc_ff2_slk = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
          if (cyc == 0 || cyc == 1) {
            const auto full = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            const float full_y_slk = tv.pinWorstSlack(seed_y, ieco::CornerMode::kLate);
            const float full_ff2_slk = tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate);
            const float y_tol = (seed == u_b2) ? 1e-13f : 10e-12f;
            check(loc.metrics.setup_wns <= full.metrics.setup_wns + 1e-13f &&
                      std::abs(loc.metrics.hold_wns - full.metrics.hold_wns) <= 1e-13f &&
                      std::abs(loc_y_slk - full_y_slk) <= y_tol &&
                      (seed != u_b2 || std::abs(loc_ff2_slk - full_ff2_slk) <= 1e-13f),
                  "propagated-clock OCV/CRPR local eval must match full OpenSTA");
          }
          tx.rollback();
        }
        const auto crpr_after = tv.globalMetrics();
        check(std::abs(crpr_after.setup_wns - crpr_base.setup_wns) <= 1e-15f &&
                  std::abs(crpr_after.setup_tns - crpr_base.setup_tns) <= 1e-15f &&
                  std::abs(crpr_after.hold_wns - crpr_base.hold_wns) <= 1e-15f &&
                  std::abs(tv.pinWorstSlack(ff2_d, ieco::CornerMode::kLate) - crpr_base_ff2) <= 1e-15f,
              "propagated-clock OCV/CRPR multi-trial rollbacks must restore bit-exact baseline");
        tv.syncFromAuthoritativeSta();
        const auto crpr_auth = tv.globalMetrics();
        check(std::abs(crpr_auth.setup_wns - crpr_base.setup_wns) <= 1e-15f &&
                  std::abs(crpr_auth.hold_wns - crpr_base.hold_wns) <= 1e-15f,
              "authoritative full STA after OCV/CRPR rollbacks must match baseline bit-exact");
        tv.clearNetParasitics(n2);
        tv.updateIncremental();
      }

      // (d) group_path + set_max_delay constraints: structural
      //     insertBuffer on a combinational net must stay on kLocalProjection and match full STA.
      const auto grp_sdc = work_dir / "group_path_struct.sdc";
      writeText(grp_sdc, R"SDC(
create_clock -name core_clk -period 250 [get_ports clk]
set_max_delay -ignore_clock_latency 200 -from [all_inputs -no_clocks] -to [all_registers]
set_max_delay -ignore_clock_latency 200 -from [all_registers] -to [all_outputs]
group_path -name in2reg -from [all_inputs -no_clocks] -to [all_registers]
group_path -name reg2reg -from [all_registers] -to [all_registers]
group_path -name reg2out -from [all_registers] -to [all_outputs]
)SDC");
      auto gcfg = ocfg;
      gcfg.sdc_path = grp_sdc.string();
      gcfg.propagate_all_clocks = true;
      check(tv.attachFromOpenSta(gcfg), "group_path structural trial attach failed");
      tv.updateIncremental();
      const auto grp_base = tv.globalMetrics();
      const auto u_inv1 = dv.findInst("u_core/u_inv1");
      const auto u_inv2 = dv.findInst("u_core/u_inv2");
      const auto n3 = dv.findNet("u_core/n3");
      const auto inv2_a = dv.findInstPin(u_inv2, "A");
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_inv1, 1));
        const ieco::PinId loads[1] = {inv2_a};
        const auto ins = dv.insertBuffer(n3, loads, m_b1);
        check(ins.ok(), "group_path structural trial insertBuffer failed");
        tv.markDirtyNet(n3);
        tv.markDirtyNet(ins.output_net);
        const auto local_res = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
        check(local_res.valid && local_res.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
              "group_path structural insertBuffer must stay on kLocalProjection");
        const auto full_res = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
        check(std::abs(local_res.metrics.setup_wns - full_res.metrics.setup_wns) < 2e-12f &&
                  std::abs(local_res.metrics.hold_wns - full_res.metrics.hold_wns) < 2e-12f,
              "group_path structural local projection must match full OpenSTA");
        tx.rollback();
      }
      const auto grp_after = tv.globalMetrics();
      check(std::abs(grp_after.setup_wns - grp_base.setup_wns) < 1e-13f &&
                std::abs(grp_after.hold_wns - grp_base.hold_wns) < 1e-13f,
            "group_path structural trial rollback must preserve baseline metrics");
    }

    // Same physical wires, different input pin capacitance. Compare an
    // early-only reference against concurrent setup/hold RC reductions.
    {
      const fs::path cap_lib = work_dir / "cap_min.lib";
      std::string text = makeLiberty("cap_min", 0.77, 0.0, 0.55);
      const auto cap = text.find("0.003;", text.find("cell (INVX1)"));
      check(cap != std::string::npos, "missing INV input cap in test Liberty");
      text.replace(cap, 5, "0.030");
      writeText(cap_lib, text);
      const auto early = ieco::CornerMode::kEarly;
      const auto late = ieco::CornerMode::kLate;
      auto read_delay = [&](const ieco::OpenStaAttachConfig& cfg, ieco::CornerMode cm) {
        check(tv.attachFromOpenSta(cfg), "RC comparison attach failed");
        tv.setNetRcTree(heavy_rc);
        tv.updateIncremental();
        return tv.elmoreDelay(inv1_a, cm, ieco::RiseFall::kRise);
      };
      auto single = ocfg;
      single.min_lib_paths.clear();
      const float expected_late = read_delay(single, late);
      single.max_lib_paths = {cap_lib.string()};
      const float expected_early = read_delay(single, early);
      auto dual = ocfg;
      dual.min_lib_paths = {cap_lib.string()};
      const float actual_late = read_delay(dual, late);
      const float actual_early = tv.elmoreDelay(inv1_a, early, ieco::RiseFall::kRise);
      std::cout << "[DUAL RC] early=" << actual_early * 1e12 << " expected=" << expected_early * 1e12
                << " late=" << actual_late * 1e12 << " expected=" << expected_late * 1e12 << "\n";
      check(std::abs(expected_early - expected_late) > 10e-12f &&
                std::abs(actual_late - expected_late) < 1e-13f &&
                std::abs(actual_early - expected_early) < 1e-13f,
            "shared wire RC must use independent per-library pin-cap reduction");
    }

    // Multi-output swaps must rebind Y -> Z on normal commits and
    // speculative swaps. A timing update alone cannot fix a stale arc set.
    {
      const auto slow = dv.findMaster("DUAL1"), fast = dv.findMaster("DUAL2");
      const auto dual = dv.createInst("dual", slow, {14000, 1000});
      const auto y = dv.createNet("dual_y"), z = dv.createNet("dual_z");
      check(dual != ieco::kInvalidId && dv.disconnectPin(ff2_d) &&
                dv.connectPin(dv.findInstPin(dual, "A"), dv.findNet("u_core/n1")) &&
                dv.connectPin(dv.findInstPin(dual, "Y"), y) &&
                dv.connectPin(dv.findInstPin(dual, "Z"), z) && dv.connectPin(ff2_d, z),
            "connect two-output timing fixture");
      const auto yp = dv.findInstPin(dual, "Y"), zp = dv.findInstPin(dual, "Z");
      auto arc_ps = [&](ieco::CornerMode cm) {
        return (tv.pinArrival(zp, cm, ieco::RiseFall::kRise) -
                tv.pinArrival(yp, cm, ieco::RiseFall::kFall)) * 1e12f;
      };
      auto verify = [&](float delay, const std::string& stage) {
        const float setup = arc_ps(ieco::CornerMode::kLate);
        const float hold = arc_ps(ieco::CornerMode::kEarly);
        std::cout << "[DUAL ARC] " << stage << " setup=" << setup << " hold=" << hold << "\n";
        check(std::abs(setup - delay) < 0.01f && std::abs(hold - delay * 0.55f) < 0.01f,
              stage + " must use current output-to-output delay in both corners");
      };
      auto cfg = ocfg;
      cfg.min_sdc_path = sdc_base.string();
      const auto ref_lib = work_dir / "link.lib";
      auto link_text = makeLiberty("link_lib", 0.7, 25.0, 0.8);
      const auto link_cap = link_text.find("max_capacitance : 0.100;");
      check(link_cap != std::string::npos, "missing link cap in fixture");
      link_text.replace(link_cap, std::string("max_capacitance : 0.100;").size(),
                        "max_capacitance : 0.025;");
      writeText(ref_lib, link_text);
      for (bool with_reference : {false, true}) {
        if (with_reference) cfg.link_lib_paths = {ref_lib.string()};
        check(tv.attachFromOpenSta(cfg), "attach output-to-output timing test");
        tv.updateIncremental();
        verify(70, "linked");
        check(std::abs(tv.pinMaxCapLimit(b1_y) - 100e-15f) < 1e-17f,
              "link library must not replace setup capacitance limits");
        check(dv.replaceMaster(dual, fast), "commit multi-output replacement");
        tv.updateIncremental();
        verify(20, "incremental");
        tv.syncFromAuthoritativeSta();
        verify(20, "recomputed");
        for (const auto accuracy : {ieco::TrialAccuracy::kLocalProjection,
                                    ieco::TrialAccuracy::kFullIncremental}) {
          {
            ieco::EcoTransaction tx(dv);
            ieco::TimingView::TrialScope scope(tv, {&dual, 1});
            check(dv.replaceMaster(dual, slow), "speculative multi-output replacement");
            const auto trial = scope.evaluateTrialDetailed(accuracy);
            check(trial.valid && trial.actual_accuracy == accuracy,
                  "multi-output fixture must exercise both local and full timing trials");
            verify(70, "speculative");
            tx.rollback();
          }
          verify(20, "rolled back");
        }
        check(dv.replaceMaster(dual, slow), "restore multi-output master");
        tv.updateIncremental();
        verify(70, "restored");
      }

      // Library defaults apply only to output pins without an explicit
      // limit. An SDC design constraint is a separate, simultaneous limit.
      const auto defaults_lib = work_dir / "defaults.lib";
      auto limits = makeLiberty("limits", 0.7, 25.0, 1.0);
      limits.insert(limits.find("  cell (BUFX1)"),
                    "  default_max_capacitance : 0.040;\n"
                    "  default_max_transition : 90;\n"
                    "  default_max_fanout : 6;\n");
      limits.insert(limits.find("max_capacitance : 0.100;"), "max_fanout : 12; ");
      writeText(defaults_lib, limits);
      cfg.link_lib_paths.clear();
      cfg.max_lib_paths = {defaults_lib.string()};
      check(tv.attachFromOpenSta(cfg), "attach library-default fixture");
      const auto ap = dv.findInstPin(dual, "A");
      check(std::abs(tv.pinMaxCapLimit(b1_y) - 100e-15f) < 1e-17f &&
                std::abs(tv.pinMaxSlewLimit(b1_y) - 300e-12f) < 1e-14f &&
                std::abs(tv.pinMaxFanoutLimit(b1_y) - 12.0f) < 1e-5f,
            "library defaults must not clamp explicit pin limits");
      check(std::abs(tv.pinMaxCapLimit(yp) - 40e-15f) < 1e-17f &&
                std::abs(tv.masterMaxCap(slow, "Y") - 40e-15f) < 1e-17f &&
                std::abs(tv.pinMaxSlewLimit(yp) - 90e-12f) < 1e-14f &&
                std::abs(tv.pinMaxFanoutLimit(yp) - 6.0f) < 1e-5f,
            "unconstrained output must inherit its own library defaults");
      check(std::isinf(tv.pinMaxSlewLimit(ap)) && std::isinf(tv.masterMaxSlew(slow, "A")) &&
                std::isinf(tv.pinMaxCapLimit(ap)) && std::isinf(tv.pinMaxFanoutLimit(ap)),
            "output defaults must not constrain input pins");
      const auto drv_sdc = work_dir / "drv.sdc";
      writeText(drv_sdc, std::string(kSdcBase) +
                         "set_max_capacitance 0.060 [current_design]\n"
                         "set_max_transition 120 [current_design]\n"
                         "set_max_fanout 8 [current_design]\n");
      cfg.sdc_path = drv_sdc.string();
      check(tv.attachFromOpenSta(cfg), "attach constrained library-default fixture");
      check(std::abs(tv.pinMaxCapLimit(b1_y) - 60e-15f) < 1e-17f &&
                std::abs(tv.pinMaxSlewLimit(b1_y) - 120e-12f) < 1e-14f &&
                std::abs(tv.pinMaxFanoutLimit(b1_y) - 8.0f) < 1e-5f &&
                std::abs(tv.pinMaxCapLimit(yp) - 40e-15f) < 1e-17f,
            "design SDC must tighten limits independently of Liberty defaults");
    }
    // All three NAND input arcs share a driver and RC network. A transient
    // Arnoldi reduction must not be reused after finishDrvrPin frees it.
    {
      const auto gates = work_dir / "three_arcs.lib";
      auto liberty = makeLiberty("three_arcs", 0.7, 25.0, 1.0);
      const auto pos = liberty.find("related_pin : \"A\";", liberty.find("cell (NAND3X1)"));
      check(pos != std::string::npos, "NAND arc fixture missing");
      liberty.replace(pos, std::string("related_pin : \"A\";").size(), "related_pin : \"A B C\";");
      writeText(gates, liberty);
      const auto nand = dv.createInst("multi_arc", m_nand3, {15000, 1000});
      const auto out = dv.findInstPin(nand, "Y");
      check(nand != ieco::kInvalidId && dv.disconnectPin(b1_y) && dv.connectPin(out, n2) &&
                dv.connectPin(dv.findInstPin(nand, "A"), dv.findNet("u_core/n1")) &&
                dv.connectPin(dv.findInstPin(nand, "B"), dv.findNet("din[0]")) &&
                dv.connectPin(dv.findInstPin(nand, "C"), dv.findNet("din[1]")),
            "connect NAND with three input arcs");
      auto cfg = ocfg;
      cfg.min_lib_paths.clear();
      cfg.max_lib_paths = {gates.string()};
      cfg.delay_calc = "arnoldi";
      check(tv.attachFromOpenSta(cfg), "attach Arnoldi calculator");
      auto tree = heavy_rc;
      tree.node_pins.front() = out;
      tv.setNetRcTree(tree);
      tv.updateIncremental();
      const auto slew = tv.pinSlew(inv1_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      check(std::isfinite(slew) && slew > 0.0f, "three-arc Arnoldi calculation must have finite slew");

      // A topology edit can leave a partial RC network until the next extraction.
      // Use the wire capacitance but do not invent a resistive path to the load.
      auto rise = [&](ieco::PinId pin) {
        return tv.pinSlew(pin, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      };
      tv.clearNetParasitics(n2);
      tv.updateIncremental();
      const float unloaded = rise(out);
      auto check_partial = [&](const ieco::NetRcTree& partial) {
        tv.setNetRcTree(partial);
        tv.updateIncremental();
        check(std::isfinite(rise(out)) && rise(out) > unloaded + 10e-12f,
              "incomplete Arnoldi tree must retain lumped wire capacitance");
        check(std::abs(rise(out) - rise(inv1_a)) < 1e-14f,
              "incomplete Arnoldi tree must not use a stale wire slew");
        tv.setNetRcTree(tree);
        tv.updateIncremental();
        check(std::abs(rise(inv1_a) - slew) < 1e-14f,
              "re-extraction must restore distributed Arnoldi delay");
      };
      auto partial = tree;
      partial.node_pins.front() = ieco::kInvalidId;
      check_partial(partial);
      partial = tree;
      partial.segments.pop_back();
      check_partial(partial);
      partial.segments.clear();
      check_partial(partial);

      // A primary input uses inputPortDelay instead of gateDelay.
      const auto din = dv.findNet("din[0]");
      const auto nand_b = dv.findInstPin(nand, "B");
      const auto port_slew = rise(nand_b);
      ieco::NetRcTree port;
      port.net = din;
      port.node_pins = {dv.netDriverPin(din), nand_b};
      port.node_cap_f = {0.0, 25e-15};
      tv.setNetRcTree(port);
      tv.updateIncremental();
      check(port_slew > 0.0f && std::abs(rise(nand_b) - port_slew) < 1e-14f,
            "an isolated input driver must preserve the imposed slew");
    }

    // Reconvergent propagated-clock CRPR pruning regression (mirrors [iECO-PREDR-VT] / [iECO-HOLD]):
    // Two launch FFs on distinct clock-leaf buffers (distinct sta::ClkInfo*) merge at a 3-input
    // NAND gate where OpenSTA's pruneCrprArrivals() prunes the short-path ClkInfo at the merge
    // output. A speculative slowdown on the short path MUST still see the merge gate's finite
    // setup required time (never +INF) and match full OpenSTA on setup WNS & pin slacks!
    {
      const auto m_dff = dv.findMaster("DFFX1");
      check(m_dff != ieco::kInvalidId, "DFFX1 master missing");
      const auto clk_net = dv.findNet("clk");
      const auto din0 = dv.findNet("din[0]");
      const auto n_clka = dv.createNet("crpr_clka");
      const auto n_clkb = dv.createNet("crpr_clkb");
      const auto n_sh_q = dv.createNet("crpr_sh_q");
      const auto n_sh_b = dv.createNet("crpr_sh_b");
      const auto n_lg_q = dv.createNet("crpr_lg_q");
      const auto n_lg_1 = dv.createNet("crpr_lg_1");
      const auto n_lg_2 = dv.createNet("crpr_lg_2");
      const auto n_mg_y = dv.createNet("crpr_mg_y");
      const auto n_post = dv.createNet("crpr_post");
      const auto n_cap_q = dv.createNet("crpr_cap_q");

      const auto u_clka = dv.createInst("u_crpr_clka", m_b2, {2000, 1000});
      const auto u_clkb = dv.createInst("u_crpr_clkb", m_b1, {4000, 1000});
      const auto u_ff_sh = dv.createInst("u_crpr_ff_sh", m_dff, {2500, 1000});
      const auto u_ff_lg = dv.createInst("u_crpr_ff_lg", m_dff, {4500, 1000});
      const auto u_ff_cap = dv.createInst("u_crpr_ff_cap", m_dff, {9000, 1000});
      const auto u_sh_buf = dv.createInst("u_crpr_sh_buf", m_b2, {3500, 1000});
      const auto u_lg_b1 = dv.createInst("u_crpr_lg_b1", m_b1, {5500, 1000});
      const auto u_lg_b2 = dv.createInst("u_crpr_lg_b2", m_b1, {6500, 1000});
      const auto u_merge = dv.createInst("u_crpr_merge", m_nand3, {7500, 1000});
      const auto u_post = dv.createInst("u_crpr_post", m_b2, {8200, 1000});

      check(dv.connectPin(dv.findInstPin(u_clka, "A"), clk_net) &&
                dv.connectPin(dv.findInstPin(u_clka, "Y"), n_clka) &&
                dv.connectPin(dv.findInstPin(u_clkb, "A"), clk_net) &&
                dv.connectPin(dv.findInstPin(u_clkb, "Y"), n_clkb) &&
                dv.connectPin(dv.findInstPin(u_ff_sh, "CK"), n_clka) &&
                dv.connectPin(dv.findInstPin(u_ff_sh, "D"), din0) &&
                dv.connectPin(dv.findInstPin(u_ff_sh, "Q"), n_sh_q) &&
                dv.connectPin(dv.findInstPin(u_ff_lg, "CK"), n_clkb) &&
                dv.connectPin(dv.findInstPin(u_ff_lg, "D"), din0) &&
                dv.connectPin(dv.findInstPin(u_ff_lg, "Q"), n_lg_q) &&
                dv.connectPin(dv.findInstPin(u_sh_buf, "A"), n_sh_q) &&
                dv.connectPin(dv.findInstPin(u_sh_buf, "Y"), n_sh_b) &&
                dv.connectPin(dv.findInstPin(u_lg_b1, "A"), n_lg_q) &&
                dv.connectPin(dv.findInstPin(u_lg_b1, "Y"), n_lg_1) &&
                dv.connectPin(dv.findInstPin(u_lg_b2, "A"), n_lg_1) &&
                dv.connectPin(dv.findInstPin(u_lg_b2, "Y"), n_lg_2) &&
                dv.connectPin(dv.findInstPin(u_merge, "A"), n_sh_b) &&
                dv.connectPin(dv.findInstPin(u_merge, "B"), n_lg_2) &&
                dv.connectPin(dv.findInstPin(u_merge, "C"), din0) &&
                dv.connectPin(dv.findInstPin(u_merge, "Y"), n_mg_y) &&
                dv.connectPin(dv.findInstPin(u_post, "A"), n_mg_y) &&
                dv.connectPin(dv.findInstPin(u_post, "Y"), n_post) &&
                dv.connectPin(dv.findInstPin(u_ff_cap, "CK"), n_clkb) &&
                dv.connectPin(dv.findInstPin(u_ff_cap, "D"), n_post) &&
                dv.connectPin(dv.findInstPin(u_ff_cap, "Q"), n_cap_q),
            "wire reconvergent CRPR pruning fixture");

      const auto prune_lib = work_dir / "crpr_prune.lib";
      auto plib = makeLiberty("crpr_prune", 0.7, 25.0, 1.0);
      const auto ppos = plib.find("related_pin : \"A\";", plib.find("cell (NAND3X1)"));
      check(ppos != std::string::npos, "NAND3X1 arc missing for CRPR pruning fixture");
      plib.replace(ppos, std::string("related_pin : \"A\";").size(), "related_pin : \"A B C\";");
      writeText(prune_lib, plib);

      const auto prune_sdc = work_dir / "crpr_prune.sdc";
      writeText(prune_sdc,
                "create_clock -name core_clk -period 420.0 [get_ports clk]\n"
                "create_clock -name vclk_io -period 420.0\n"
                "set_input_delay 180.0 -clock vclk_io [get_ports {din[0] din[1]}]\n"
                "set_output_delay 10.0 -clock core_clk [get_ports dout[0]]\n"
                "set_timing_derate -early 0.90\n"
                "set_timing_derate -late 1.10\n");

      auto pcfg = ocfg;
      pcfg.max_lib_paths = {prune_lib.string()};
      pcfg.min_lib_paths.clear();
      pcfg.sdc_path = prune_sdc.string();
      pcfg.propagate_all_clocks = true;
      check(tv.attachFromOpenSta(pcfg), "attach reconvergent CRPR pruning fixture");
      tv.updateIncremental();

      const auto sh_y = dv.findInstPin(u_sh_buf, "Y");
      const auto mg_y = dv.findInstPin(u_merge, "Y");
      const auto cap_d = dv.findInstPin(u_ff_cap, "D");
      const auto base_p = tv.globalMetrics();

      // Add heavy RC on n_sh_b + downsize u_sh_buf (BUFX2 -> BUFX1) so the short path slows down
      // past the long path and craters setup WNS!
      ieco::NetRcTree slow_rc;
      slow_rc.net = n_sh_b;
      slow_rc.node_pins = {sh_y, dv.findInstPin(u_merge, "A")};
      slow_rc.node_cap_f = {0.0, 40e-15};
      slow_rc.segments = {{0, 1, 2500.0, 40e-15}};

      float loc_sh_slk = 0.0f, loc_mg_slk = 0.0f, loc_wns = 0.0f;
      float full_sh_slk = 0.0f, full_mg_slk = 0.0f, full_wns = 0.0f;
      {
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_sh_buf, 1));
        check(dv.replaceMaster(u_sh_buf, m_b1), "CRPR prune slowdown replaceMaster failed");
        tv.setNetRcTree(slow_rc);
        const auto loc = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
        check(loc.valid && loc.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
              "CRPR pruned-branch slowdown must evaluate on kLocalProjection");
        loc_sh_slk = tv.pinWorstSlack(sh_y, ieco::CornerMode::kLate);
        loc_mg_slk = tv.pinWorstSlack(mg_y, ieco::CornerMode::kLate);
        loc_wns = loc.metrics.setup_wns;
        const auto full = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
        check(full.valid, "CRPR pruned-branch full eval must be valid");
        full_sh_slk = tv.pinWorstSlack(sh_y, ieco::CornerMode::kLate);
        full_mg_slk = tv.pinWorstSlack(mg_y, ieco::CornerMode::kLate);
        full_wns = full.metrics.setup_wns;
        tx.rollback();
      }
      std::cout << "[CRPR-PRUNE] base_wns=" << base_p.setup_wns * 1e12f
                << "ps | loc_wns=" << loc_wns * 1e12f << "ps full_wns=" << full_wns * 1e12f
                << "ps | sh_y=" << loc_sh_slk * 1e12f << "/" << full_sh_slk * 1e12f
                << "ps | mg_y=" << loc_mg_slk * 1e12f << "/" << full_mg_slk * 1e12f << "ps\n";
      check(full_wns < base_p.setup_wns - 20e-12f,
            "fixture must actually trigger a >20ps setup WNS crater when short path slows down");
      check(std::isfinite(loc_sh_slk) && loc_sh_slk < -50e-12f &&
                loc_mg_slk < -50e-12f && loc_wns < base_p.setup_wns - 50e-12f &&
                std::abs(loc_sh_slk - full_sh_slk) < 25e-12f &&
                std::abs(loc_wns - full_wns) < 25e-12f,
            "local CRPR trial on OpenSTA-pruned short path must detect setup crater (not +INF)");

      // Interleaved rapid commit/rollback loop (mirrors [iECO-PREDR-VT]): verify bit-exact parity!
      for (int step = 0; step < 6; ++step) {
        const ieco::InstId target = (step % 2 == 0) ? u_sh_buf : u_lg_b1;
        const ieco::MasterId cand = (step % 2 == 0) ? m_b1 : m_b2;
        const bool do_commit = (step == 1 || step == 4);
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&target, 1));
          check(dv.replaceMaster(target, cand), "interleaved VT-loop replaceMaster failed");
          (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          if (do_commit) tx.commit();
          else tx.rollback();
        }
        if (do_commit) tv.updateIncremental();
        const auto m_inc = tv.globalMetrics();
        const float slk_inc = tv.pinWorstSlack(cap_d, ieco::CornerMode::kLate);
        tv.syncFromAuthoritativeSta();
        const auto m_auth = tv.globalMetrics();
        const float slk_auth = tv.pinWorstSlack(cap_d, ieco::CornerMode::kLate);
        check(std::abs(m_inc.setup_wns - m_auth.setup_wns) <= 1e-14f &&
                  std::abs(m_inc.setup_tns - m_auth.setup_tns) <= 1e-14f &&
                  std::abs(m_inc.hold_wns - m_auth.hold_wns) <= 1e-14f &&
                  std::abs(slk_inc - slk_auth) <= 1e-14f,
              "interleaved commit/rollback loop must stay bit-exact with authoritative OpenSTA");
      }
    }

    // 11. Path-Group Classification (launch x capture) & Raw reg2reg/reg2icg Metrics:
    // Verify that:
    //   (a) in2reg paths are classified as "in2reg:..." (NEVER polluting reg2reg!),
    //   (b) reg2icg paths are classified as "reg2icg:..." and tracked separately from reg2reg,
    //   (c) reg2out paths are classified as "reg2out:...",
    //   (d) a severely negative reg2icg or in2reg WNS NEVER hides a positive raw reg2reg WNS!
    {
      auto& dv = sess_opensta.design();
      auto& tv = sess_opensta.timing();
      const auto grp_lib = work_dir / "grp_cls.lib";
      writeText(grp_lib, R"LIB(
library(grp_cls) {
  delay_model : table_lookup;
  time_unit : "1ps";
  voltage_unit : "1V";
  current_unit : "1uA";
  capacitive_load_unit(1, ff);
  pulling_resistance_unit : "1ohm";
  slew_derate_from_library : 1.0;
  slew_lower_threshold_pct_rise : 20.0;
  slew_upper_threshold_pct_rise : 80.0;
  slew_lower_threshold_pct_fall : 20.0;
  slew_upper_threshold_pct_fall : 80.0;
  input_threshold_pct_rise : 50.0;
  input_threshold_pct_fall : 50.0;
  output_threshold_pct_rise : 50.0;
  output_threshold_pct_fall : 50.0;
  lu_table_template(d2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1("10, 100");
    index_2("5, 50");
  }
  lu_table_template(c2x2) {
    variable_1 : related_pin_transition;
    variable_2 : constrained_pin_transition;
    index_1("10, 100");
    index_2("10, 100");
  }
  cell(BUFX2) {
    area : 2.0;
    pin(A) { direction : input; capacitance : 2.0; }
    pin(Y) {
      direction : output; function : "A"; max_capacitance : 200.0;
      timing() {
        related_pin : "A"; timing_sense : positive_unate;
        cell_rise(d2x2) { values("20, 40", "25, 45"); }
        cell_fall(d2x2) { values("20, 40", "25, 45"); }
        rise_transition(d2x2) { values("15, 30", "20, 35"); }
        fall_transition(d2x2) { values("15, 30", "20, 35"); }
      }
    }
  }
  cell(BUFS) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 2.0; }
    pin(Y) {
      direction : output; function : "A"; max_capacitance : 200.0;
      timing() {
        related_pin : "A"; timing_sense : positive_unate;
        cell_rise(d2x2) { values("180, 220", "190, 230"); }
        cell_fall(d2x2) { values("180, 220", "190, 230"); }
        rise_transition(d2x2) { values("20, 40", "25, 45"); }
        fall_transition(d2x2) { values("20, 40", "25, 45"); }
      }
    }
  }
  cell(DFFX1) {
    area : 4.0;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 2.0; }
    pin(D) {
      direction : input; capacitance : 2.0;
      timing() {
        related_pin : "CK"; timing_type : setup_rising;
        rise_constraint(c2x2) { values("20, 20", "20, 20"); }
        fall_constraint(c2x2) { values("20, 20", "20, 20"); }
      }
      timing() {
        related_pin : "CK"; timing_type : hold_rising;
        rise_constraint(c2x2) { values("5, 5", "5, 5"); }
        fall_constraint(c2x2) { values("5, 5", "5, 5"); }
      }
    }
    pin(Q) {
      direction : output; function : "IQ"; max_capacitance : 200.0;
      timing() {
        related_pin : "CK"; timing_type : rising_edge;
        cell_rise(d2x2) { values("40, 60", "45, 65"); }
        cell_fall(d2x2) { values("40, 60", "45, 65"); }
        rise_transition(d2x2) { values("15, 30", "20, 35"); }
        fall_transition(d2x2) { values("15, 30", "20, 35"); }
      }
    }
  }
  cell(ICGX1) {
    area : 3.0;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    statetable("CK E", "ENL") {
      table : "L L : - : L, L H : - : H, H - : - : N";
    }
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 2.0; }
    pin(E) {
      direction : input; clock_gate_enable_pin : true; capacitance : 2.0;
      timing() {
        related_pin : "CK"; timing_type : setup_rising;
        rise_constraint(c2x2) { values("25, 25", "25, 25"); }
        fall_constraint(c2x2) { values("25, 25", "25, 25"); }
      }
      timing() {
        related_pin : "CK"; timing_type : hold_rising;
        rise_constraint(c2x2) { values("5, 5", "5, 5"); }
        fall_constraint(c2x2) { values("5, 5", "5, 5"); }
      }
    }
    pin(ECK) {
      direction : output; clock_gate_out_pin : true; function : "(CK & ENL)"; max_capacitance : 200.0;
      timing() {
        related_pin : "CK"; timing_sense : positive_unate;
        cell_rise(d2x2) { values("30, 50", "35, 55"); }
        cell_fall(d2x2) { values("30, 50", "35, 55"); }
        rise_transition(d2x2) { values("15, 30", "20, 35"); }
        fall_transition(d2x2) { values("15, 30", "20, 35"); }
      }
    }
  }
}
)LIB");

      const auto grp_lef = work_dir / "grp_cls.lef";
      writeText(grp_lef, R"LEF(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
SITE CORE CLASS CORE ; SIZE 1.0 BY 2.0 ; END CORE
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.4 ; WIDTH 0.2 ; END M1
MACRO BUFX2 CLASS CORE ; SIZE 2.0 BY 2.0 ; SITE CORE ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.2 0.2 0.4 0.4 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.6 0.2 1.8 0.4 ; END END Y
END BUFX2
MACRO BUFS CLASS CORE ; SIZE 1.0 BY 2.0 ; SITE CORE ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.2 0.2 0.4 0.4 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.6 0.2 0.8 0.4 ; END END Y
END BUFS
MACRO DFFX1 CLASS CORE ; SIZE 4.0 BY 2.0 ; SITE CORE ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.2 0.2 0.4 0.4 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.0 0.2 1.2 0.4 ; END END D
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 3.6 0.2 3.8 0.4 ; END END Q
END DFFX1
MACRO ICGX1 CLASS CORE ; SIZE 3.0 BY 2.0 ; SITE CORE ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.2 0.2 0.4 0.4 ; END END CK
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.0 0.2 1.2 0.4 ; END END E
  PIN ECK DIRECTION OUTPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 2.6 0.2 2.8 0.4 ; END END ECK
END ICGX1
END LIBRARY
)LEF");

      const auto grp_def = work_dir / "grp_cls.def";
      writeText(grp_def, R"DEF(
VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN grp_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 CORE 0 0 N DO 20 BY 1 STEP 1000 0 ;
COMPONENTS 6 ;
  - u_ff_in DFFX1 + PLACED ( 2000 0 ) N ;
  - u_ff_r2r DFFX1 + PLACED ( 6000 0 ) N ;
  - u_fast BUFX2 + PLACED ( 4000 0 ) N ;
  - u_slow_icg BUFS + PLACED ( 4000 2000 ) N ;
  - u_icg ICGX1 + PLACED ( 8000 2000 ) N ;
  - u_ff_gated DFFX1 + PLACED ( 12000 2000 ) N ;
END COMPONENTS
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 0 ) N ;
END PINS
NETS 8 ;
  - clk ( PIN clk ) ( u_ff_in CK ) ( u_ff_r2r CK ) ( u_icg CK ) + USE CLOCK ;
  - din ( PIN din ) ( u_ff_in D ) ;
  - n_q1 ( u_ff_in Q ) ( u_fast A ) ( u_slow_icg A ) ;
  - n_r2r ( u_fast Y ) ( u_ff_r2r D ) ;
  - n_en ( u_slow_icg Y ) ( u_icg E ) ;
  - n_eck ( u_icg ECK ) ( u_ff_gated CK ) + USE CLOCK ;
  - n_g_d ( u_ff_r2r Q ) ( u_ff_gated D ) ( PIN dout ) ;
  - n_g_q ( u_ff_gated Q ) ;
END NETS
END DESIGN
)DEF");

      // Period 200ps:
      // - in2reg (din -> u_ff_in/D): input_delay=210ps => NEGATIVE (-30ps)
      // - reg2icg (u_ff_in/Q -> u_slow_icg -> u_icg/E): ~40+180+25=245ps => NEGATIVE (~-45ps)
      // - reg2reg (u_ff_in/Q -> u_fast -> u_ff_r2r/D): ~40+20+20=80ps => POSITIVE (~+120ps)!
      // - reg2out (u_ff_r2r/Q -> dout): output_delay=190ps => NEGATIVE (~-30ps)
      const auto grp_sdc = work_dir / "grp_cls.sdc";
      writeText(grp_sdc, R"SDC(
create_clock -name clk -period 200 [get_ports clk]
set_input_delay -clock clk 210 [get_ports din]
set_output_delay -clock clk 190 [get_ports dout]
)SDC");

      idb::IdbBuilder grp_builder;
      std::vector<std::string> grp_lefs{grp_lef.string()};
      grp_builder.buildLef(grp_lefs);
      grp_builder.buildDef(grp_def.string());
      sess_opensta.flushAllAndDetach();
      check(dv.attach(grp_builder.get_def_service()->get_design(),
                      grp_builder.get_def_service()->get_layout()),
            "attach group-classification fixture failed");
      ieco::OpenStaAttachConfig gcfg;
      gcfg.max_lib_paths = {grp_lib.string()};
      gcfg.sdc_path = grp_sdc.string();
      check(tv.attachFromOpenSta(gcfg), "attachFromOpenSta group-classification fixture failed");
      tv.updateIncremental();

      const auto gsnap = tv.collectTaggedChecks({}, /*include_all_endpoints=*/true);
      check(gsnap.complete, "group-classification collectTaggedChecks must be complete");
      bool saw_in2reg = false, saw_reg2reg = false, saw_reg2icg = false, saw_reg2out = false;
      for (const auto& tc : gsnap.entries) {
        if (tc.corner != ieco::CornerMode::kLate || tc.coverage != ieco::CheckCoverage::kFinite) continue;
        if (tc.group.rfind("in2reg:", 0) == 0) saw_in2reg = true;
        if (tc.group.rfind("reg2reg:", 0) == 0) saw_reg2reg = true;
        if (tc.group.rfind("reg2icg:", 0) == 0) saw_reg2icg = true;
        if (tc.group.rfind("reg2out:", 0) == 0) saw_reg2out = true;
      }
      check(saw_in2reg && saw_reg2reg && saw_reg2icg && saw_reg2out,
            "collectTaggedChecks must classify in2reg, reg2reg, reg2icg, and reg2out distinctly");

      const auto gm = tv.groupMetrics();
      const auto det = tv.globalMetricsDetailed();
      check(gm.valid, "groupMetrics() must be valid on OpenStaIncBackend");
      check(gm.reg2reg.measured_setup_endpoints >= 2u && gm.reg2reg.raw_setup_wns > 50e-12f,
            "raw reg2reg setup WNS must remain strictly positive (+50ps+) despite negative in2reg/reg2icg/reg2out");
      check(gm.reg2icg.measured_setup_endpoints >= 1u && gm.reg2icg.raw_setup_wns < -20e-12f,
            "raw reg2icg setup WNS must capture negative enable setup violation");
      check(gm.io.measured_setup_endpoints >= 2u && gm.io.raw_setup_wns < -10e-12f,
            "raw io setup WNS must capture negative in2reg/reg2out violations without polluting reg2reg");
      check(std::abs(det.raw_reg2reg_setup_wns - gm.reg2reg.raw_setup_wns) < 1e-14f &&
                std::abs(det.raw_reg2icg_setup_wns - gm.reg2icg.raw_setup_wns) < 1e-14f,
            "globalMetricsDetailed raw reg2reg/reg2icg fields must match groupMetrics()");
      check(det.metrics.setup_wns < -20e-12f,
            "global clamped setup_wns must still reflect the overall worst negative endpoint");

      // Sparse reconcileReclaimedSlots regression: paused-EventBus structural trial rollback
      // both with TrialScope and without TrialScope must restore exact OpenSTA consistency.
      {
        const ieco::NetId n_r2r = dv.findNet("n_r2r");
        const ieco::PinId ff_r2r_d = dv.findInstPin(dv.findInst("u_ff_r2r"), "D");
        const ieco::MasterId m_fast = dv.findMaster("BUFX2");
        const float wns_base = tv.globalMetrics().setup_wns;
        const uint32_t inst_slots_base = dv.numInstSlots();
        const uint32_t net_slots_base = dv.numNetSlots();
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          const ieco::InstId u_fast = dv.findInst("u_fast");
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_fast, 1));
          const auto ins = dv.insertBuffer(n_r2r, std::span<const ieco::PinId>(&ff_r2r_d, 1), m_fast);
          check(ins.ok(), "paused trial insertBuffer failed");
          tv.markDirtyNet(n_r2r);
          tv.markDirtyNet(ins.output_net);
          (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          tx.rollback();
        }
        tv.reconcileReclaimedSlots();
        check(dv.numInstSlots() == inst_slots_base && dv.numNetSlots() == net_slots_base,
              "TrialScope rollback must reclaim slots");
        check(std::abs(tv.globalMetrics().setup_wns - wns_base) < 1e-13f,
              "sparse reconcileReclaimedSlots after TrialScope rollback must preserve timing");

        // Now WITHOUT TrialScope (updateIncremental -> rollback -> reconcileReclaimedSlots):
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          const auto ins = dv.insertBuffer(n_r2r, std::span<const ieco::PinId>(&ff_r2r_d, 1), m_fast);
          check(ins.ok(), "non-scope insertBuffer failed");
          tv.markDirtyInst(ins.buffer);
          tv.markDirtyNet(n_r2r);
          tv.markDirtyNet(ins.output_net);
          tv.updateIncremental();
          tx.rollback();
        }
        tv.reconcileReclaimedSlots();
        tv.updateIncremental();
        check(std::abs(tv.globalMetrics().setup_wns - wns_base) < 1e-13f,
              "sparse reconcileReclaimedSlots after non-scope rollback must sync OpenSTA cleanly");
      }

      // High-fanout DRV completeness & ICG equivalence regression: kFullIncremental must never
      // skip DRV slew refresh on a >128-pin net with unchanged RC while reporting complete_drv.
      {
        const auto drv_lib = work_dir / "hfn_drv.lib";
        writeText(drv_lib, R"LIB(
library(hfn_drv_lib) {
  delay_model : table_lookup;
  time_unit : "1ps";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1, pf);
  slew_lower_threshold_pct_rise : 20;
  slew_upper_threshold_pct_rise : 80;
  slew_lower_threshold_pct_fall : 20;
  slew_upper_threshold_pct_fall : 80;
  input_threshold_pct_rise : 50;
  input_threshold_pct_fall : 50;
  output_threshold_pct_rise : 50;
  output_threshold_pct_fall : 50;
  default_max_transition : 100.0;
  lu_table_template(t2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("10.0, 100.0");
    index_2 ("0.01, 2.0");
  }
  cell(BUFX4) {
    area : 4.0;
    pin(A) { direction : input; capacitance : 0.010; max_transition : 100.0; }
    pin(Y) {
      direction : output; function : "A"; max_capacitance : 10.0; max_transition : 100.0;
      timing() {
        related_pin : "A"; timing_sense : positive_unate;
        cell_rise(t2x2) { values("15, 25", "20, 30"); }
        cell_fall(t2x2) { values("15, 25", "20, 30"); }
        rise_transition(t2x2) { values("15, 35", "20, 40"); }
        fall_transition(t2x2) { values("15, 35", "20, 40"); }
      }
    }
  }
  cell(BUFX1) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.010; max_transition : 100.0; }
    pin(Y) {
      direction : output; function : "A"; max_capacitance : 10.0; max_transition : 100.0;
      timing() {
        related_pin : "A"; timing_sense : positive_unate;
        cell_rise(t2x2) { values("40, 180", "50, 200"); }
        cell_fall(t2x2) { values("40, 180", "50, 200"); }
        rise_transition(t2x2) { values("40, 220", "50, 240"); }
        fall_transition(t2x2) { values("40, 220", "50, 240"); }
      }
    }
  }
  cell(ICGX1) {
    area : 2.0;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    statetable("CK E", "IQ") { table : "L L : - : L, L H : - : H, H - : - : N"; }
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.005; }
    pin(E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.004; }
    pin(ECK) {
      direction : output; clock_gate_out_pin : true; function : "(CK & IQ)";
      timing() {
        related_pin : "CK"; timing_sense : positive_unate;
        cell_rise(t2x2) { values("20, 40", "25, 45"); }
        cell_fall(t2x2) { values("20, 40", "25, 45"); }
        rise_transition(t2x2) { values("15, 30", "20, 35"); }
        fall_transition(t2x2) { values("15, 30", "20, 35"); }
      }
    }
  }
  cell(ICGX2) {
    area : 4.0;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    statetable("CK E", "IQ") { table : "L L : - : L, L H : - : H, H - : - : N"; }
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.006; }
    pin(E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.004; }
    pin(ECK) {
      direction : output; clock_gate_out_pin : true; function : "(CK & IQ)";
      timing() {
        related_pin : "CK"; timing_sense : positive_unate;
        cell_rise(t2x2) { values("15, 25", "18, 28"); }
        cell_fall(t2x2) { values("15, 25", "18, 28"); }
        rise_transition(t2x2) { values("10, 20", "12, 22"); }
        fall_transition(t2x2) { values("10, 20", "12, 22"); }
      }
    }
  }
  cell(ICGX2_INV) {
    area : 4.0;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    statetable("CK E", "IQ") { table : "L L : - : H, L H : - : L, H - : - : N"; }
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.006; }
    pin(E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.004; }
    pin(ECK) {
      direction : output; clock_gate_out_pin : true; function : "(CK & IQ)";
      timing() {
        related_pin : "CK"; timing_sense : positive_unate;
        cell_rise(t2x2) { values("15, 25", "18, 28"); }
        cell_fall(t2x2) { values("15, 25", "18, 28"); }
        rise_transition(t2x2) { values("10, 20", "12, 22"); }
        fall_transition(t2x2) { values("10, 20", "12, 22"); }
      }
    }
  }
  cell(ICGX_NO_ST) {
    area : 4.0;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.006; }
    pin(E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.004; }
    pin(ECK) {
      direction : output; clock_gate_out_pin : true; function : "(CK & E)";
      timing() {
        related_pin : "CK"; timing_sense : positive_unate;
        cell_rise(t2x2) { values("15, 25", "18, 28"); }
        cell_fall(t2x2) { values("15, 25", "18, 28"); }
        rise_transition(t2x2) { values("10, 20", "12, 22"); }
        fall_transition(t2x2) { values("10, 20", "12, 22"); }
      }
    }
  }
  cell(ICGX4) {
    area : 6.0;
    clock_gating_integrated_cell : latch_negedge_precontrol;
    statetable("CK E", "IQ") { table : "H L : - : L, H H : - : H, L - : - : N"; }
    pin(CK) { direction : input; clock : true; clock_gate_clock_pin : true; capacitance : 0.008; }
    pin(E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.004; }
    pin(ECK) {
      direction : output; clock_gate_out_pin : true; function : "(!CK | IQ)";
      timing() {
        related_pin : "CK"; timing_sense : positive_unate;
        cell_rise(t2x2) { values("12, 20", "15, 22"); }
        cell_fall(t2x2) { values("12, 20", "15, 22"); }
        rise_transition(t2x2) { values("8, 16", "10, 18"); }
        fall_transition(t2x2) { values("8, 16", "10, 18"); }
      }
    }
  }
}
)LIB");
        const auto drv_lef = work_dir / "hfn_drv.lef";
        writeText(drv_lef, R"LEF(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.5 ; WIDTH 0.2 ; END M1
SITE CORE CLASS CORE ; SIZE 1.0 BY 2.0 ; END CORE
MACRO BUFX4 CLASS CORE ; SIZE 2.0 BY 2.0 ; SITE CORE ;
  PIN A DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.1 0.1 0.3 0.3 ; END END A
  PIN Y DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 1.5 0.1 1.7 0.3 ; END END Y
END BUFX4
MACRO BUFX1 CLASS CORE ; SIZE 1.0 BY 2.0 ; SITE CORE ;
  PIN A DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.1 0.1 0.3 0.3 ; END END A
  PIN Y DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 0.5 0.1 0.7 0.3 ; END END Y
END BUFX1
MACRO ICGX1 CLASS CORE ; SIZE 2.0 BY 2.0 ; SITE CORE ;
  PIN CK DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.1 0.1 0.3 0.3 ; END END CK
  PIN E DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.5 0.1 0.7 0.3 ; END END E
  PIN ECK DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 1.5 0.1 1.7 0.3 ; END END ECK
END ICGX1
MACRO ICGX2 CLASS CORE ; SIZE 3.0 BY 2.0 ; SITE CORE ;
  PIN CK DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.1 0.1 0.3 0.3 ; END END CK
  PIN E DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.5 0.1 0.7 0.3 ; END END E
  PIN ECK DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 1.5 0.1 1.7 0.3 ; END END ECK
END ICGX2
MACRO ICGX2_INV CLASS CORE ; SIZE 3.0 BY 2.0 ; SITE CORE ;
  PIN CK DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.1 0.1 0.3 0.3 ; END END CK
  PIN E DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.5 0.1 0.7 0.3 ; END END E
  PIN ECK DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 1.5 0.1 1.7 0.3 ; END END ECK
END ICGX2_INV
MACRO ICGX_NO_ST CLASS CORE ; SIZE 3.0 BY 2.0 ; SITE CORE ;
  PIN CK DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.1 0.1 0.3 0.3 ; END END CK
  PIN E DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.5 0.1 0.7 0.3 ; END END E
  PIN ECK DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 1.5 0.1 1.7 0.3 ; END END ECK
END ICGX_NO_ST
MACRO ICGX4 CLASS CORE ; SIZE 4.0 BY 2.0 ; SITE CORE ;
  PIN CK DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.1 0.1 0.3 0.3 ; END END CK
  PIN E DIRECTION INPUT ; PORT LAYER M1 ; RECT 0.5 0.1 0.7 0.3 ; END END E
  PIN ECK DIRECTION OUTPUT ; PORT LAYER M1 ; RECT 1.5 0.1 1.7 0.3 ; END END ECK
END ICGX4
END LIBRARY
)LEF");
        constexpr int kLoads = 135;
        std::string def_s =
            "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN hfn_drv_top ;\n"
            "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 300000 10000 ) ;\n"
            "ROW ROW_0 CORE 0 0 N DO 200 BY 1 STEP 1000 0 ;\n"
            "COMPONENTS " + std::to_string(kLoads + 1) + " ;\n"
            "  - u_drv BUFX4 + PLACED ( 1000 0 ) N ;\n";
        for (int i = 0; i < kLoads; ++i) {
          def_s += "  - u_ld_" + std::to_string(i) + " BUFX1 + PLACED ( " +
                   std::to_string(3000 + i * 1000) + " 0 ) N ;\n";
        }
        def_s += "END COMPONENTS\nPINS 2 ;\n"
                 "  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 0 ) N ;\n"
                 "  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 299000 0 ) N ;\n"
                 "END PINS\nNETS 3 ;\n"
                 "  - din ( PIN din ) ( u_drv A ) ;\n"
                 "  - n_big ( u_drv Y )";
        for (int i = 0; i < kLoads; ++i) {
          def_s += " ( u_ld_" + std::to_string(i) + " A )";
        }
        def_s += " ;\n  - dout ( u_ld_0 Y ) ( PIN dout ) ;\nEND NETS\nEND DESIGN\n";
        const auto drv_def = work_dir / "hfn_drv.def";
        writeText(drv_def, def_s);
        const auto drv_sdc = work_dir / "hfn_drv.sdc";
        writeText(drv_sdc,
                  "create_clock -name vclk -period 1000\n"
                  "set_input_delay -clock vclk 10 [get_ports din]\n"
                  "set_output_delay -clock vclk 10 [get_ports dout]\n"
                  "set_max_transition 100.0 [current_design]\n");

        idb::IdbBuilder drv_builder;
        std::vector<std::string> drv_lefs{drv_lef.string()};
        drv_builder.buildLef(drv_lefs);
        drv_builder.buildDef(drv_def.string());
        sess_opensta.flushAllAndDetach();
        check(dv.attach(drv_builder.get_def_service()->get_design(),
                        drv_builder.get_def_service()->get_layout()),
              "high-fanout DRV test attach design failed");
        ieco::OpenStaAttachConfig drv_cfg;
        drv_cfg.max_lib_paths = {drv_lib.string()};
        drv_cfg.sdc_path = drv_sdc.string();
        check(tv.attachFromOpenSta(drv_cfg), "high-fanout DRV test attachFromOpenSta failed");
        tv.updateIncremental();
        tv.rebuildAllDrvSets();
        const auto drv_base = tv.globalMetricsDetailed();
        check(drv_base.complete_drv && drv_base.metrics.slew_violations == 0u,
              "baseline with BUFX4 driving 135 loads must have 0 slew violations");

        // Semantic ICG equivalence must include ICGX2, exclude same-edge inverted-statetable
        // ICGX2_INV, exclude opposite-polarity ICGX4, and fail closed on ICGX_NO_ST.
        const ieco::MasterId m_icg1 = dv.findMaster("ICGX1");
        const ieco::MasterId m_icg2 = dv.findMaster("ICGX2");
        const ieco::MasterId m_icg2_inv = dv.findMaster("ICGX2_INV");
        const ieco::MasterId m_icg_no_st = dv.findMaster("ICGX_NO_ST");
        const ieco::MasterId m_icg4 = dv.findMaster("ICGX4");
        const auto eq_icg = tv.equivMasters(m_icg1);
        check(std::find(eq_icg.begin(), eq_icg.end(), m_icg2) != eq_icg.end(),
              "semantic equivMasters(ICGX1) must include compatible ICGX2");
        check(std::find(eq_icg.begin(), eq_icg.end(), m_icg2_inv) == eq_icg.end(),
              "semantic equivMasters(ICGX1) must exclude same-edge inverted-Statetable ICGX2_INV");
        check(std::find(eq_icg.begin(), eq_icg.end(), m_icg4) == eq_icg.end(),
              "semantic equivMasters(ICGX1) must exclude opposite-polarity ICGX4");
        const auto eq_no_st = tv.equivMasters(m_icg_no_st);
        check(eq_no_st.size() == 1 && eq_no_st[0] == m_icg_no_st,
              "semantic equivMasters(ICGX_NO_ST) must fail closed to singleton");

        // High-fanout DRV & multi-eval TrialScope test: downsize u_drv (BUFX4 -> BUFX1) on
        // 135-load net, then upsize back (BUFX1 -> BUFX4) inside the same TrialScope.
        const ieco::InstId u_drv = dv.findInst("u_drv");
        const ieco::MasterId m_buf1 = dv.findMaster("BUFX1");
        const ieco::MasterId m_buf4 = dv.findMaster("BUFX4");
        {
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_drv, 1));
          check(dv.replaceMaster(u_drv, m_buf1), "high-fanout replaceMaster BUFX4->BUFX1 failed");
          const auto det_first = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(det_first.complete_drv, "kFullIncremental must report complete_drv after full coverage");
          check(det_first.metrics.slew_violations >= static_cast<uint32_t>(kLoads),
                "kFullIncremental must catch all 135+ receiver slew violations on >128-pin net");
          // 2nd eval in same TrialScope after restoring BUFX4 must refresh DRVs (not reuse stale count).
          check(dv.replaceMaster(u_drv, m_buf4), "2nd-eval replaceMaster BUFX1->BUFX4 failed");
          const auto det_second = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(det_second.complete_drv && det_second.metrics.slew_violations == 0u,
                "2nd evaluateTrial(kFullIncremental) in same TrialScope must refresh DRVs to 0");
          tx.rollback();
        }
        const auto drv_restored = tv.globalMetricsDetailed();
        check(drv_restored.metrics.slew_violations == 0u,
              "high-fanout rollback must restore 0 slew violations");

        // Temporary setClockNet(n_big, true) + DRV rebuild + rollback must not let sparse
        // reconcileReclaimedSlots() fast-return with data-net DRV violations erased.
        const ieco::NetId n_big = dv.findNet("n_big");
        check(n_big != ieco::kInvalidId, "clock-flag test n_big net missing");
        check(dv.replaceMaster(u_drv, m_buf1), "clock-flag test replaceMaster BUFX4->BUFX1 failed");
        tv.updateIncremental();
        tv.rebuildAllDrvSets();
        check(tv.globalMetricsDetailed().metrics.slew_violations >= static_cast<uint32_t>(kLoads),
              "clock-flag precondition: n_big must have >=135 slew violations as data net");
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          dv.setClockNet(n_big, true);
          tv.rebuildAllDrvSets();
          check(tv.globalMetricsDetailed().metrics.slew_violations == 0u,
                "temporary clock-net marking must mask n_big DRV violations");
          tx.rollback();
        }
        tv.reconcileReclaimedSlots();
        tv.updateIncremental();
        check(tv.globalMetricsDetailed().metrics.slew_violations >= static_cast<uint32_t>(kLoads),
              "reconcileReclaimedSlots after rolled-back setClockNet must restore data-net DRVs");

        // Paused-callback master swap followed by syncFromAuthoritativeSta() before
        // reconcileReclaimedSlots() must reconcile logged mutations without dropping them.
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          check(dv.replaceMaster(u_drv, m_buf4), "paused replaceMaster BUFX1->BUFX4 failed");
        }
        tv.syncFromAuthoritativeSta();
        tv.rebuildAllDrvSets();
        check(tv.globalMetricsDetailed().metrics.slew_violations == 0u,
              "syncFromAuthoritativeSta must reconcile paused-callback master swap before advancing seq");
        // Detach before drv_builder goes out of scope so flushAllAndDetach never touches freed iDB.
        sess_opensta.flushAllAndDetach();
      }

      // 11. Incremental cached recomputeGlobalMetrics parity, memory-macro regClkToQ local
      //     structural trial, and phase2 downstream driver snapshot rollback zero-drift.
      {
        const auto inc_lef = work_dir / "inc_mem.lef";
        const auto inc_lib = work_dir / "inc_mem.lib";
        const auto inc_sdc = work_dir / "inc_mem.sdc";
        const auto inc_def = work_dir / "inc_mem.def";

        writeText(inc_lef, R"LEF(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M1
SITE CoreSite
  CLASS CORE ;
  SIZE 0.2 BY 1.0 ;
END CoreSite
MACRO BUFX1
  CLASS CORE ;
  SIZE 0.4 BY 1.0 ;
  SITE CoreSite ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END
  END Y
END BUFX1
MACRO BUFX2
  CLASS CORE ;
  SIZE 0.6 BY 1.0 ;
  SITE CoreSite ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.45 0.1 0.55 0.2 ; END
  END Y
END BUFX2
MACRO DFFX1
  CLASS CORE ;
  SIZE 0.8 BY 1.0 ;
  SITE CoreSite ;
  PIN CK
    DIRECTION INPUT ;
    USE CLOCK ;
    PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END
  END CK
  PIN D
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END
  END D
  PIN Q
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.65 0.1 0.75 0.2 ; END
  END Q
END DFFX1
MACRO MEMX1
  CLASS BLOCK ;
  SIZE 2.0 BY 2.0 ;
  PIN CK
    DIRECTION INPUT ;
    USE CLOCK ;
    PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END
  END CK
  PIN Q
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT LAYER M1 ; RECT 1.8 0.1 1.9 0.2 ; END
  END Q
END MEMX1
END LIBRARY
)LEF");

        writeText(inc_lib, R"LIB(
library(inc_mem_lib) {
  delay_model : table_lookup ;
  time_unit : "1ps" ;
  voltage_unit : "1V" ;
  current_unit : "1mA" ;
  capacitive_load_unit (1, pf) ;
  pulling_resistance_unit : "1kohm" ;
  slew_lower_threshold_pct_rise : 20.0 ;
  slew_upper_threshold_pct_rise : 80.0 ;
  slew_lower_threshold_pct_fall : 20.0 ;
  slew_upper_threshold_pct_fall : 80.0 ;
  input_threshold_pct_rise : 50.0 ;
  input_threshold_pct_fall : 50.0 ;
  output_threshold_pct_rise : 50.0 ;
  output_threshold_pct_fall : 50.0 ;
  lu_table_template(t2x2) {
    variable_1 : input_net_transition ;
    variable_2 : total_output_net_capacitance ;
    index_1 ("10.0, 100.0") ;
    index_2 ("0.005, 0.050") ;
  }
  lu_table_template(c2x2) {
    variable_1 : related_pin_transition ;
    variable_2 : constrained_pin_transition ;
    index_1 ("10.0, 100.0") ;
    index_2 ("10.0, 100.0") ;
  }
  cell(BUFX1) {
    area : 1.0 ;
    pin(A) { direction : input ; capacitance : 0.004 ; }
    pin(Y) {
      direction : output ;
      function : "A" ;
      max_capacitance : 0.200 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("25.0, 65.0", "35.0, 80.0") ; }
        cell_fall(t2x2) { values("25.0, 65.0", "35.0, 80.0") ; }
        rise_transition(t2x2) { values("15.0, 55.0", "20.0, 65.0") ; }
        fall_transition(t2x2) { values("15.0, 55.0", "20.0, 65.0") ; }
      }
    }
  }
  cell(BUFX2) {
    area : 2.0 ;
    pin(A) { direction : input ; capacitance : 0.008 ; }
    pin(Y) {
      direction : output ;
      function : "A" ;
      max_capacitance : 0.400 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("15.0, 35.0", "22.0, 45.0") ; }
        cell_fall(t2x2) { values("15.0, 35.0", "22.0, 45.0") ; }
        rise_transition(t2x2) { values("10.0, 30.0", "14.0, 38.0") ; }
        fall_transition(t2x2) { values("10.0, 30.0", "14.0, 38.0") ; }
      }
    }
  }
  cell(DFFX1) {
    area : 4.0 ;
    ff(IQ, IQN) { clocked_on : "CK" ; next_state : "D" ; }
    pin(CK) { direction : input ; clock : true ; capacitance : 0.005 ; }
    pin(D) {
      direction : input ;
      capacitance : 0.003 ;
      timing() {
        related_pin : "CK" ;
        timing_type : setup_rising ;
        rise_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
        fall_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
      }
      timing() {
        related_pin : "CK" ;
        timing_type : hold_rising ;
        rise_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
        fall_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
      }
    }
    pin(Q) {
      direction : output ;
      function : "IQ" ;
      timing() {
        related_pin : "CK" ;
        timing_type : rising_edge ;
        cell_rise(t2x2) { values("40.0, 80.0", "50.0, 95.0") ; }
        cell_fall(t2x2) { values("40.0, 80.0", "50.0, 95.0") ; }
        rise_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
        fall_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
      }
    }
  }
  cell(MEMX1) {
    area : 50.0 ;
    is_macro_cell : true ;
    memory() { type : ram ; address_width : 4 ; word_width : 1 ; }
    pin(CK) { direction : input ; clock : true ; capacitance : 0.010 ; }
    pin(Q) {
      direction : output ;
      max_capacitance : 0.300 ;
      timing() {
        related_pin : "CK" ;
        timing_type : rising_edge ;
        cell_rise(t2x2) { values("90.0, 150.0", "105.0, 175.0") ; }
        cell_fall(t2x2) { values("90.0, 150.0", "105.0, 175.0") ; }
        rise_transition(t2x2) { values("20.0, 65.0", "26.0, 75.0") ; }
        fall_transition(t2x2) { values("20.0, 65.0", "26.0, 75.0") ; }
      }
    }
  }
}
)LIB");

        writeText(inc_sdc, R"SDC(
create_clock -name clk -period 180.0 [get_ports clk]
set_input_delay -clock clk 10.0 [get_ports din]
set_output_delay -clock clk 10.0 [get_ports dout]
)SDC");

        writeText(inc_def, R"DEF(
VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN inc_mem_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW r0 CoreSite 0 0 N DO 80 BY 1 STEP 200 0 ;
ROW r1 CoreSite 0 2000 N DO 80 BY 1 STEP 200 0 ;
COMPONENTS 6 ;
  - u_mem MEMX1 + FIXED ( 0 4000 ) N ;
  - u_b1 BUFX1 + PLACED ( 3000 0 ) N ;
  - u_b2 BUFX1 + PLACED ( 5000 0 ) N ;
  - u_ff1 DFFX1 + PLACED ( 7000 0 ) N ;
  - u_ff2 DFFX1 + PLACED ( 1000 2000 ) N ;
  - u_ff3 DFFX1 + PLACED ( 9000 2000 ) N ;
END COMPONENTS
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 12000 2000 ) N ;
END PINS
NETS 7 ;
  - clk ( PIN clk ) ( u_mem CK ) ( u_ff1 CK ) ( u_ff2 CK ) ( u_ff3 CK ) + USE CLOCK ;
  - din ( PIN din ) ( u_ff2 D ) + USE SIGNAL ;
  - n_mq ( u_mem Q ) ( u_b1 A ) + USE SIGNAL ;
  - n_b1 ( u_b1 Y ) ( u_b2 A ) + USE SIGNAL ;
  - n_b2 ( u_b2 Y ) ( u_ff1 D ) + USE SIGNAL ;
  - n_f2 ( u_ff2 Q ) ( u_ff3 D ) + USE SIGNAL ;
  - dout ( u_ff3 Q ) ( PIN dout ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");

        idb::IdbBuilder inc_builder;
        std::vector<std::string> inc_lefs{inc_lef.string()};
        inc_builder.buildLef(inc_lefs);
        inc_builder.buildDef(inc_def.string());
        check(dv.attach(inc_builder.get_def_service()->get_design(),
                        inc_builder.get_def_service()->get_layout()),
              "inc_mem test attach design failed");
        ieco::OpenStaAttachConfig inc_cfg;
        inc_cfg.max_lib_paths = {inc_lib.string()};
        inc_cfg.sdc_path = inc_sdc.string();
        check(tv.attachFromOpenSta(inc_cfg), "inc_mem attachFromOpenSta failed");
        tv.updateIncremental();

        const ieco::InstId u_mem = dv.findInst("u_mem");
        const ieco::InstId ub1 = dv.findInst("u_b1");
        const ieco::InstId ub2 = dv.findInst("u_b2");
        const ieco::InstId uff1 = dv.findInst("u_ff1");
        const ieco::MasterId mb1 = dv.findMaster("BUFX1");
        const ieco::MasterId mb2 = dv.findMaster("BUFX2");
        const ieco::NetId n_mq = dv.findNet("n_mq");
        const ieco::PinId ub1_a = dv.findInstPin(ub1, "A");
        const ieco::PinId ub1_y = dv.findInstPin(ub1, "Y");
        const ieco::PinId uff1_d = dv.findInstPin(uff1, "D");

        // 11a. Memory-macro CK->Q structural trial uses local delta-launch and matches full STA,
        //      and phase2 downstream driver (u_b1) snapshot rollback leaves zero slew/arrival drift.
        const float pre_b1_slew = tv.pinSlew(ub1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        const float pre_ff1_arr = tv.pinArrival(uff1_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
        const auto pre_m = tv.globalMetrics();
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_mem, 1));
          const auto ins = dv.insertBuffer(n_mq, std::span<const ieco::PinId>(&ub1_a, 1), mb2);
          check(ins.ok(), "memory macro structural insertBuffer failed");
          tv.markDirtyNet(n_mq);
          tv.markDirtyNet(ins.output_net);
          const auto fast_m = scope.evaluateTrial();
          const auto full_m = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(std::abs(fast_m.setup_wns - full_m.metrics.setup_wns) < 3e-12f &&
                    std::abs(fast_m.hold_wns - full_m.metrics.hold_wns) < 3e-12f,
                "memory macro regClkToQ structural trial must agree with full OpenSTA");
          tx.rollback();
        }
        tv.updateIncremental();
        check(std::abs(tv.pinSlew(ub1_y, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                       pre_b1_slew) < 1e-13f &&
                  std::abs(tv.pinArrival(uff1_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                           pre_ff1_arr) < 1e-13f &&
                  std::abs(tv.globalMetrics().setup_wns - pre_m.setup_wns) < 1e-13f,
              "memory macro structural trial + phase2 rollback must leave zero drift");

        // 11b. Incremental cached recomputeGlobalMetrics must stay bit-exact with authoritative
        //      full sync across resize, buffer insert, buffer remove, and clock latency offset.
        auto verifyIncVsFull = [&](const char* label) {
          tv.updateIncremental();
          const auto inc_m = tv.globalMetrics();
          const auto inc_g = tv.groupMetrics();
          const auto inc_ep = tv.measuredEndpointPins();
          tv.syncFromAuthoritativeSta();
          const auto full_m = tv.globalMetrics();
          const auto full_g = tv.groupMetrics();
          const auto full_ep = tv.measuredEndpointPins();
          check(std::abs(inc_m.setup_wns - full_m.setup_wns) < 1e-13f &&
                    std::abs(inc_m.setup_tns - full_m.setup_tns) < 1e-13f &&
                    std::abs(inc_m.hold_wns - full_m.hold_wns) < 1e-13f &&
                    std::abs(inc_m.hold_tns - full_m.hold_tns) < 1e-13f &&
                    std::abs(inc_g.reg2reg.raw_setup_wns - full_g.reg2reg.raw_setup_wns) < 1e-13f &&
                    std::abs(inc_g.reg2reg.setup_tns - full_g.reg2reg.setup_tns) < 1e-13f &&
                    std::abs(inc_g.io.raw_setup_wns - full_g.io.raw_setup_wns) < 1e-13f &&
                    inc_ep.setup == full_ep.setup && inc_ep.hold == full_ep.hold,
                label);
        };
        check(dv.replaceMaster(ub1, mb2), "inc parity replaceMaster failed");
        verifyIncVsFull("incremental endpoint cache must match full STA after resize");
        const auto ins2 = dv.insertBuffer(n_mq, std::span<const ieco::PinId>(&ub1_a, 1), mb1);
        check(ins2.ok(), "inc parity insertBuffer failed");
        verifyIncVsFull("incremental endpoint cache must match full STA after insertBuffer");
        check(dv.removeBuffer(ins2.buffer), "inc parity removeBuffer failed");
        verifyIncVsFull("incremental endpoint cache must match full STA after removeBuffer");
        check(dv.replaceMaster(ub2, mb2), "inc parity replaceMaster 2 failed");
        verifyIncVsFull("incremental endpoint cache must match full STA after second resize");
        sess_opensta.flushAllAndDetach();
      }

      // 12. Generated-clock (Genclks) P0/P1/P2 regressions:
      //     (a) Exact minidemo_io SPI_SCK (-edges {2 4 6} on bidirect PAD) buffer insertion on
      //         PAD/A + deliberate EdgeId recycling -> zero crash & fresh-STA parity.
      //     (b) Deleting / port-renaming a clock-defining instance rejects safely before mutating
      //         OpenSTA, and soft-delete inside a full-eval TrialScope stays UAF-free on rollback.
      //     (c) Repeated genclk-fanin insert/remove through TrialScope rollback & commit.
      //     (d) Same-frame local resize (#1) -> genclk structural edit (#2) -> clean rollback.
      //     (e) Propagated genclk source-path RC-only trial & commit (SDC set_propagated_clock).
      //     (f) Dual-mode (min_sdc_path) generated clock present only in hold SDC.
      //     (g) Cascaded generated clocks with inferred master rewired clk_a -> clk_b.
      //     (h) Connect-only new driver to >64-pin (70-pin) protected load net.
      //     (i) Nested TrialScope: inner genclk commit does not get clobbered by outer exit.
      //     (j) Unrelated 100x resize rollbacks + unrelated FF/CK disconnect stay local & drift-free.
      {
        const auto gc_lef = work_dir / "genclk.lef";
        const auto gc_lib = work_dir / "genclk.lib";
        const auto gc_lib_min = work_dir / "genclk_min.lib";
        const auto gc_def = work_dir / "genclk.def";
        const auto gc_sdc = work_dir / "genclk.sdc";
        const auto gc_sdc_prop = work_dir / "genclk_prop.sdc";
        const auto gc_sdc_setup_nogen = work_dir / "genclk_setup_nogen.sdc";

        writeText(gc_lef, R"LEF(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M1
SITE CoreSite
  CLASS CORE ;
  SIZE 0.2 BY 1.0 ;
END CoreSite
MACRO BUFX1
  CLASS CORE ; SIZE 0.4 BY 1.0 ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END END Y
END BUFX1
MACRO BUFX2
  CLASS CORE ; SIZE 0.6 BY 1.0 ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.1 0.55 0.2 ; END END Y
END BUFX2
MACRO BUFX1Z
  CLASS CORE ; SIZE 0.4 BY 1.0 ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END A
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END END Z
END BUFX1Z
MACRO DFFX1
  CLASS CORE ; SIZE 0.8 BY 1.0 ; SITE CoreSite ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END END D
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.1 0.75 0.2 ; END END Q
END DFFX1
MACRO DFFNX1
  CLASS CORE ; SIZE 0.8 BY 1.0 ; SITE CoreSite ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END END D
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.1 0.75 0.2 ; END END Q
END DFFNX1
MACRO PDBSDU
  CLASS PAD ; SIZE 2.0 BY 2.0 ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN PAD DIRECTION INOUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.8 0.1 1.9 0.2 ; END END PAD
END PDBSDU
END LIBRARY
)LEF");

        auto makeGcLib = [](const std::string& name, double scale) {
          auto d = [&](double v) { return std::to_string(v * scale); };
          return "library(" + name + ") {\n"
              "  delay_model : table_lookup;\n"
              "  time_unit : \"1ps\";\n"
              "  voltage_unit : \"1V\";\n"
              "  current_unit : \"1mA\";\n"
              "  capacitive_load_unit (1, pf);\n"
              "  pulling_resistance_unit : \"1kohm\";\n"
              "  slew_lower_threshold_pct_rise : 20.0;\n"
              "  slew_upper_threshold_pct_rise : 80.0;\n"
              "  slew_lower_threshold_pct_fall : 20.0;\n"
              "  slew_upper_threshold_pct_fall : 80.0;\n"
              "  input_threshold_pct_rise : 50.0;\n"
              "  input_threshold_pct_fall : 50.0;\n"
              "  output_threshold_pct_rise : 50.0;\n"
              "  output_threshold_pct_fall : 50.0;\n"
              "  lu_table_template(t2x2) {\n"
              "    variable_1 : input_net_transition;\n"
              "    variable_2 : total_output_net_capacitance;\n"
              "    index_1 (\"10.0, 100.0\");\n"
              "    index_2 (\"0.005, 0.050\");\n"
              "  }\n"
              "  lu_table_template(c2x2) {\n"
              "    variable_1 : related_pin_transition;\n"
              "    variable_2 : constrained_pin_transition;\n"
              "    index_1 (\"10.0, 100.0\");\n"
              "    index_2 (\"10.0, 100.0\");\n"
              "  }\n"
              "  cell(BUFX1) {\n"
              "    area : 1.0;\n"
              "    pin(A) { direction : input; capacitance : 0.004; }\n"
              "    pin(Y) { direction : output; function : \"A\"; max_capacitance : 0.250;\n"
              "      timing() { related_pin : \"A\"; timing_sense : positive_unate;\n"
              "        cell_rise(t2x2) { values(\"" + d(40) + ", " + d(120) + "\", \"" + d(55) + ", " + d(150) + "\"); }\n"
              "        cell_fall(t2x2) { values(\"" + d(38) + ", " + d(115) + "\", \"" + d(52) + ", " + d(145) + "\"); }\n"
              "        rise_transition(t2x2) { values(\"" + d(18) + ", " + d(65) + "\", \"" + d(28) + ", " + d(85) + "\"); }\n"
              "        fall_transition(t2x2) { values(\"" + d(16) + ", " + d(60) + "\", \"" + d(26) + ", " + d(80) + "\"); }\n"
              "      }\n"
              "    }\n"
              "  }\n"
              "  cell(BUFX2) {\n"
              "    area : 2.0;\n"
              "    pin(A) { direction : input; capacitance : 0.008; }\n"
              "    pin(Y) { direction : output; function : \"A\"; max_capacitance : 0.500;\n"
              "      timing() { related_pin : \"A\"; timing_sense : positive_unate;\n"
              "        cell_rise(t2x2) { values(\"" + d(20) + ", " + d(55) + "\", \"" + d(28) + ", " + d(70) + "\"); }\n"
              "        cell_fall(t2x2) { values(\"" + d(19) + ", " + d(52) + "\", \"" + d(27) + ", " + d(67) + "\"); }\n"
              "        rise_transition(t2x2) { values(\"" + d(12) + ", " + d(35) + "\", \"" + d(18) + ", " + d(45) + "\"); }\n"
              "        fall_transition(t2x2) { values(\"" + d(11) + ", " + d(33) + "\", \"" + d(17) + ", " + d(43) + "\"); }\n"
              "      }\n"
              "    }\n"
              "  }\n"
              "  cell(BUFX1Z) {\n"
              "    area : 1.0;\n"
              "    pin(A) { direction : input; capacitance : 0.004; }\n"
              "    pin(Z) { direction : output; function : \"A\"; max_capacitance : 0.250;\n"
              "      timing() { related_pin : \"A\"; timing_sense : positive_unate;\n"
              "        cell_rise(t2x2) { values(\"" + d(40) + ", " + d(120) + "\", \"" + d(55) + ", " + d(150) + "\"); }\n"
              "        cell_fall(t2x2) { values(\"" + d(38) + ", " + d(115) + "\", \"" + d(52) + ", " + d(145) + "\"); }\n"
              "        rise_transition(t2x2) { values(\"" + d(18) + ", " + d(65) + "\", \"" + d(28) + ", " + d(85) + "\"); }\n"
              "        fall_transition(t2x2) { values(\"" + d(16) + ", " + d(60) + "\", \"" + d(26) + ", " + d(80) + "\"); }\n"
              "      }\n"
              "    }\n"
              "  }\n"
              "  cell(DFFX1) {\n"
              "    area : 4.0;\n"
              "    ff(IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; }\n"
              "    pin(CK) { direction : input; clock : true; capacitance : 0.005; }\n"
              "    pin(D) { direction : input; capacitance : 0.003;\n"
              "      timing() { related_pin : \"CK\"; timing_type : setup_rising;\n"
              "        rise_constraint(c2x2) { values(\"15.0, 20.0\", \"20.0, 25.0\"); }\n"
              "        fall_constraint(c2x2) { values(\"15.0, 20.0\", \"20.0, 25.0\"); }\n"
              "      }\n"
              "      timing() { related_pin : \"CK\"; timing_type : hold_rising;\n"
              "        rise_constraint(c2x2) { values(\"5.0, 5.0\", \"5.0, 5.0\"); }\n"
              "        fall_constraint(c2x2) { values(\"5.0, 5.0\", \"5.0, 5.0\"); }\n"
              "      }\n"
              "    }\n"
              "    pin(Q) { direction : output; function : \"IQ\"; max_capacitance : 0.300;\n"
              "      timing() { related_pin : \"CK\"; timing_type : rising_edge;\n"
              "        cell_rise(t2x2) { values(\"" + d(50) + ", " + d(90) + "\", \"" + d(60) + ", " + d(110) + "\"); }\n"
              "        cell_fall(t2x2) { values(\"" + d(48) + ", " + d(86) + "\", \"" + d(58) + ", " + d(106) + "\"); }\n"
              "        rise_transition(t2x2) { values(\"" + d(20) + ", " + d(50) + "\", \"" + d(25) + ", " + d(65) + "\"); }\n"
              "        fall_transition(t2x2) { values(\"" + d(19) + ", " + d(48) + "\", \"" + d(24) + ", " + d(62) + "\"); }\n"
              "      }\n"
              "    }\n"
              "  }\n"
              "  cell(DFFNX1) {\n"
              "    area : 4.0;\n"
              "    ff(IQ, IQN) { clocked_on : \"!CK\"; next_state : \"D\"; }\n"
              "    pin(CK) { direction : input; clock : true; capacitance : 0.005; }\n"
              "    pin(D) { direction : input; capacitance : 0.003;\n"
              "      timing() { related_pin : \"CK\"; timing_type : setup_falling;\n"
              "        rise_constraint(c2x2) { values(\"15.0, 20.0\", \"20.0, 25.0\"); }\n"
              "        fall_constraint(c2x2) { values(\"15.0, 20.0\", \"20.0, 25.0\"); }\n"
              "      }\n"
              "      timing() { related_pin : \"CK\"; timing_type : hold_falling;\n"
              "        rise_constraint(c2x2) { values(\"5.0, 5.0\", \"5.0, 5.0\"); }\n"
              "        fall_constraint(c2x2) { values(\"5.0, 5.0\", \"5.0, 5.0\"); }\n"
              "      }\n"
              "    }\n"
              "    pin(Q) { direction : output; function : \"IQ\"; max_capacitance : 0.300;\n"
              "      timing() { related_pin : \"CK\"; timing_type : falling_edge;\n"
              "        cell_rise(t2x2) { values(\"" + d(50) + ", " + d(90) + "\", \"" + d(60) + ", " + d(110) + "\"); }\n"
              "        cell_fall(t2x2) { values(\"" + d(48) + ", " + d(86) + "\", \"" + d(58) + ", " + d(106) + "\"); }\n"
              "        rise_transition(t2x2) { values(\"" + d(20) + ", " + d(50) + "\", \"" + d(25) + ", " + d(65) + "\"); }\n"
              "        fall_transition(t2x2) { values(\"" + d(19) + ", " + d(48) + "\", \"" + d(24) + ", " + d(62) + "\"); }\n"
              "      }\n"
              "    }\n"
              "  }\n"
              "  cell(PDBSDU) {\n"
              "    area : 20.0;\n"
              "    pad_cell : true;\n"
              "    pin(A) { direction : input; capacitance : 0.010; }\n"
              "    pin(PAD) { direction : inout; function : \"A\"; max_capacitance : 1.000;\n"
              "      timing() { related_pin : \"A\"; timing_sense : positive_unate;\n"
              "        cell_rise(t2x2) { values(\"" + d(60) + ", " + d(110) + "\", \"" + d(75) + ", " + d(135) + "\"); }\n"
              "        cell_fall(t2x2) { values(\"" + d(58) + ", " + d(105) + "\", \"" + d(72) + ", " + d(130) + "\"); }\n"
              "        rise_transition(t2x2) { values(\"" + d(25) + ", " + d(55) + "\", \"" + d(32) + ", " + d(70) + "\"); }\n"
              "        fall_transition(t2x2) { values(\"" + d(24) + ", " + d(52) + "\", \"" + d(30) + ", " + d(68) + "\"); }\n"
              "      }\n"
              "    }\n"
              "  }\n"
              "}\n";
        };
        writeText(gc_lib, makeGcLib("genclk_lib", 1.0));
        writeText(gc_lib_min, makeGcLib("genclk_min_lib", 0.6));

        writeText(gc_def, R"DEF(
VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN genclk_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 20000 ) ;
ROW r0 CoreSite 0 0 N DO 160 BY 1 STEP 200 0 ;
ROW r1 CoreSite 0 2000 N DO 160 BY 1 STEP 200 0 ;
COMPONENTS 14 ;
  - u_div_ff DFFNX1 + PLACED ( 2000 0 ) N ;
  - u_sck_drv BUFX1 + PLACED ( 4000 0 ) N ;
  - u_spi_sck_pad PDBSDU + FIXED ( 18000 0 ) N ;
  - u_mosi_ff DFFX1 + PLACED ( 2000 2000 ) N ;
  - u_mosi_buf BUFX1 + PLACED ( 4000 2000 ) N ;
  - u_unrel_ff1 DFFX1 + PLACED ( 6000 2000 ) N ;
  - u_unrel_buf BUFX1 + PLACED ( 8000 2000 ) N ;
  - u_unrel_ff2 DFFX1 + PLACED ( 10000 2000 ) N ;
  - u_unrel_ff3 DFFX1 + PLACED ( 12000 2000 ) N ;
  - u_src_buf BUFX1 + PLACED ( 14000 0 ) N ;
  - u_g1_buf BUFX1 + PLACED ( 16000 0 ) N ;
  - u_g2_buf BUFX1 + PLACED ( 16800 0 ) N ;
  - u_g2_ff DFFX1 + PLACED ( 18000 2000 ) N ;
  - u_g2_cap DFFX1 + PLACED ( 19000 2000 ) N ;
END COMPONENTS
PINS 6 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - clk_b + NET clk_b + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 4000 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - spi_sck + NET spi_sck + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 20000 0 ) N ;
  - spi_mosi + NET spi_mosi + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 20000 2000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 20000 4000 ) N ;
END PINS
NETS 16 ;
  - clk ( PIN clk ) ( u_div_ff CK ) ( u_mosi_ff CK ) ( u_unrel_ff1 CK ) ( u_unrel_ff2 CK ) ( u_unrel_ff3 CK ) ( u_src_buf A ) + USE CLOCK ;
  - clk_b ( PIN clk_b ) + USE CLOCK ;
  - din ( PIN din ) ( u_div_ff D ) ( u_mosi_ff D ) ( u_unrel_ff1 D ) ( u_unrel_ff3 D ) ( u_g2_ff D ) + USE SIGNAL ;
  - n_div_q ( u_div_ff Q ) ( u_sck_drv A ) + USE SIGNAL ;
  - n_sck_a ( u_sck_drv Y ) ( u_spi_sck_pad A ) + USE SIGNAL ;
  - spi_sck ( u_spi_sck_pad PAD ) ( PIN spi_sck ) + USE SIGNAL ;
  - n_mosi_q ( u_mosi_ff Q ) ( u_mosi_buf A ) + USE SIGNAL ;
  - spi_mosi ( u_mosi_buf Y ) ( PIN spi_mosi ) + USE SIGNAL ;
  - n_u1 ( u_unrel_ff1 Q ) ( u_unrel_buf A ) + USE SIGNAL ;
  - n_u2 ( u_unrel_buf Y ) ( u_unrel_ff2 D ) + USE SIGNAL ;
  - n_src ( u_src_buf Y ) ( u_g1_buf A ) + USE SIGNAL ;
  - n_g1 ( u_g1_buf Y ) ( u_g2_buf A ) + USE SIGNAL ;
  - n_g2 ( u_g2_buf Y ) ( u_g2_ff CK ) ( u_g2_cap CK ) + USE SIGNAL ;
  - n_g2q ( u_g2_ff Q ) ( u_g2_cap D ) + USE SIGNAL ;
  - dout ( u_unrel_ff2 Q ) ( PIN dout ) + USE SIGNAL ;
  - n_u3q ( u_unrel_ff3 Q ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");

        writeText(gc_sdc, R"SDC(
create_clock -name SYS -period 400.0 -waveform {0 200.0} [get_ports clk]
create_clock -name SYS_B -period 700.0 -waveform {0 350.0} [get_ports clk_b]
create_generated_clock -name SPI_SCK -source [get_ports clk] -edges {2 4 6} [get_pins u_spi_sck_pad/PAD]
create_generated_clock -name GCLK1 -source [get_pins u_src_buf/Y] -divide_by 2 [get_pins u_g1_buf/Y]
create_generated_clock -name GCLK2 -source [get_pins u_g1_buf/Y] -divide_by 2 [get_pins u_g2_buf/Y]
set_input_delay -clock SYS 20.0 [get_ports din]
set_output_delay 120.0 -max -clock SPI_SCK -reference_pin [get_pins u_spi_sck_pad/PAD] [get_ports spi_mosi]
set_output_delay -50.0 -min -clock SPI_SCK -reference_pin [get_pins u_spi_sck_pad/PAD] [get_ports spi_mosi]
set_output_delay 20.0 -clock SYS [get_ports dout]
)SDC");

        writeText(gc_sdc_prop, R"SDC(
create_clock -name SYS -period 400.0 -waveform {0 200.0} [get_ports clk]
create_clock -name SYS_B -period 700.0 -waveform {0 350.0} [get_ports clk_b]
create_generated_clock -name SPI_SCK -source [get_ports clk] -edges {2 4 6} [get_pins u_spi_sck_pad/PAD]
set_propagated_clock [get_clocks {SYS SPI_SCK}]
set_input_delay -clock SYS 20.0 [get_ports din]
set_output_delay 120.0 -max -clock SPI_SCK -reference_pin [get_pins u_spi_sck_pad/PAD] [get_ports spi_mosi]
set_output_delay -50.0 -min -clock SPI_SCK -reference_pin [get_pins u_spi_sck_pad/PAD] [get_ports spi_mosi]
set_output_delay 20.0 -clock SYS [get_ports dout]
)SDC");

        writeText(gc_sdc_setup_nogen, R"SDC(
create_clock -name SYS -period 400.0 -waveform {0 200.0} [get_ports clk]
set_input_delay -clock SYS 20.0 [get_ports din]
set_output_delay 20.0 -clock SYS [get_ports {dout spi_mosi}]
)SDC");

        idb::IdbBuilder gc_builder;
        std::vector<std::string> gc_lefs{gc_lef.string()};
        gc_builder.buildLef(gc_lefs);
        gc_builder.buildDef(gc_def.string());

        ieco::EcoSession gc_sess;
        auto& gdv = gc_sess.design();
        auto& gtv = gc_sess.timing();
        check(gdv.attach(gc_builder.get_def_service()->get_design(),
                         gc_builder.get_def_service()->get_layout()),
              "genclk test attach design failed");
        ieco::OpenStaAttachConfig gc_cfg;
        gc_cfg.max_lib_paths = {gc_lib.string()};
        gc_cfg.min_lib_paths = {gc_lib_min.string()};
        gc_cfg.sdc_path = gc_sdc.string();
        gc_cfg.thread_count = 2;
        check(gtv.attachFromOpenSta(gc_cfg), "genclk attachFromOpenSta failed");
        gtv.updateIncremental();

        auto verifyFreshParity = [&](const ieco::OpenStaAttachConfig& cfg,
                                     const std::vector<std::pair<ieco::NetId, ieco::NetRcTree>>& rcs,
                                     const char* label) {
          gtv.updateIncremental();
          gtv.ensureRequiredsReady();
          const auto inc_m = gtv.globalMetrics();
          const auto inc_g = gtv.groupMetrics();
          const auto ends = gtv.findPathEnds(ieco::CornerMode::kLate, 8);
          check(!ends.empty(), std::string(label) + ": findPathEnds empty");

          ieco::EventBus fresh_bus;
          ieco::TimingView fresh_tv(gdv, fresh_bus);
          check(fresh_tv.attachFromOpenSta(cfg),
                std::string(label) + ": fresh attachFromOpenSta failed");
          for (const auto& [nid, tree] : rcs) {
            if (gdv.isNetAlive(nid)) fresh_tv.setNetRcTree(tree);
          }
          fresh_tv.updateIncremental();
          fresh_tv.ensureRequiredsReady();
          const auto ref_m = fresh_tv.globalMetrics();
          const auto ref_g = fresh_tv.groupMetrics();
          fresh_tv.detach();
          check(std::abs(inc_m.setup_wns - ref_m.setup_wns) < 1e-12f &&
                    std::abs(inc_m.setup_tns - ref_m.setup_tns) < 1e-12f &&
                    std::abs(inc_m.hold_wns - ref_m.hold_wns) < 1e-12f &&
                    std::abs(inc_m.hold_tns - ref_m.hold_tns) < 1e-12f &&
                    std::abs(inc_g.io.raw_setup_wns - ref_g.io.raw_setup_wns) < 1e-12f &&
                    std::abs(inc_g.io.raw_hold_wns - ref_g.io.raw_hold_wns) < 1e-12f,
                std::string(label) + ": incremental vs fresh OpenSTA mismatch");
        };

        const ieco::MasterId gm_b1 = gdv.findMaster("BUFX1");
        const ieco::MasterId gm_b2 = gdv.findMaster("BUFX2");
        const ieco::MasterId gm_b1z = gdv.findMaster("BUFX1Z");
        const ieco::InstId g_pad = gdv.findInst("u_spi_sck_pad");
        const ieco::InstId g_sck_drv = gdv.findInst("u_sck_drv");
        const ieco::InstId g_src_buf = gdv.findInst("u_src_buf");
        const ieco::InstId g_g1_buf = gdv.findInst("u_g1_buf");
        const ieco::InstId g_ubuf = gdv.findInst("u_unrel_buf");
        const ieco::InstId g_uff2 = gdv.findInst("u_unrel_ff2");
        const ieco::InstId g_uff3 = gdv.findInst("u_unrel_ff3");
        const ieco::PinId g_pad_a = gdv.findInstPin(g_pad, "A");
        const ieco::PinId g_uff2_d = gdv.findInstPin(g_uff2, "D");
        const ieco::PinId g_uff3_ck = gdv.findInstPin(g_uff3, "CK");
        const ieco::NetId g_n_sck_a = gdv.findNet("n_sck_a");
        const ieco::NetId g_n_u1 = gdv.findNet("n_u1");
        const ieco::PinId g_ubuf_a = gdv.findInstPin(g_ubuf, "A");

        // 12a. Exact minidemo_io SPI_SCK reproducer: buffer PAD/A AND insert unrelated buffers so
        //      deleted wire EdgeId on PAD/A is recycled onto an unrelated net, then updateTiming +
        //      findRequireds! Before the Genclks fix this segfaulted in RequiredCmp::requiredsSave.
        {
          ieco::EcoTransaction tx(gdv);
          const auto ins_sck =
              gdv.insertBuffer(g_n_sck_a, std::span<const ieco::PinId>(&g_pad_a, 1), gm_b2);
          check(ins_sck.ok(), "12a insertBuffer on SPI_SCK PAD/A failed");
          // Force EdgeId recycling onto an unrelated net in the exact same incremental batch.
          const auto ins_unrel =
              gdv.insertBuffer(g_n_u1, std::span<const ieco::PinId>(&g_ubuf_a, 1), gm_b1);
          check(ins_unrel.ok(), "12a unrelated insertBuffer failed");
          tx.commit();
          verifyFreshParity(gc_cfg, {}, "12a SPI_SCK PAD/A buffer + EdgeId recycling");
          check(gdv.removeBuffer(ins_unrel.buffer), "12a cleanup unrelated buffer");
          check(gdv.removeBuffer(ins_sck.buffer), "12a cleanup SPI_SCK buffer");
          verifyFreshParity(gc_cfg, {}, "12a SPI_SCK buffer removal parity");
        }

        // 12b. Clock-definition instance lifetime guard (noexcept, UAF-free):
        //      - TrialScope soft-delete + kFullIncremental + rollback preserves GCLK1/GCLK2 intact;
        //      - TrialScope soft-delete + kFullIncremental + COMMIT cleanly detaches GCLK1 inside
        //        ~TrialScope() without std::terminate() or UAF;
        //      - Permanent port-renaming replacement cleanly detaches GCLK1 without UAF.
        {
          // 12b-1: Soft-delete of clock-def inst inside TrialScope + kFullIncremental + rollback
          {
            ieco::ScopedCallbackPause pause(gc_sess.eventBus());
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_g1_buf, 1));
            check(gdv.destroyInst(g_g1_buf), "12b-1 trial soft-delete u_g1_buf");
            (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            tx.rollback();
          }
          gtv.reconcileReclaimedSlots();
          verifyFreshParity(gc_cfg, {}, "12b-1 soft-delete trial + rollback UAF-free parity");

          // 12b-2: Soft-delete of clock-def inst inside TrialScope + kFullIncremental + COMMIT
          //        (must NOT throw out of noexcept ~TrialScope() or UAF in OpenSTA!)
          {
            ieco::EcoTransaction outer_restore(gdv);
            {
              ieco::ScopedCallbackPause pause(gc_sess.eventBus());
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_g1_buf, 1));
              check(gdv.destroyInst(g_g1_buf), "12b-2 trial soft-delete u_g1_buf for commit");
              (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
              tx.commit();
            }
            gtv.updateIncremental();
            const auto ends_after_del = gtv.findPathEnds(ieco::CornerMode::kLate, 8);
            check(!ends_after_del.empty(), "12b-2 OpenSTA healthy after committed clock-def delete");
            outer_restore.rollback();
          }
          check(gtv.attachFromOpenSta(gc_cfg), "12b-2 re-attach after clock-def commit");
          gtv.updateIncremental();

          // 12b-3: Speculative port-renaming replacement of clock-def inst inside TrialScope +
          //        rollback (both direct BUFX1->BUFX1Z AND multi-eval BUFX1->BUFX2->BUFX1Z!)
          //        must preserve GCLK1/GCLK2 WITHOUT re-attaching!
          {
            ieco::ScopedCallbackPause pause(gc_sess.eventBus());
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_g1_buf, 1));
            check(gdv.replaceMaster(g_g1_buf, gm_b1z),
                  "12b-3 speculative port-rename u_g1_buf -> BUFX1Z");
            (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            tx.rollback();
          }
          gtv.reconcileReclaimedSlots();
          verifyFreshParity(gc_cfg, {},
                            "12b-3 speculative clock-def port-rename rollback preserves clocks");
          {
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_g1_buf, 1));
            check(gdv.replaceMaster(g_g1_buf, gm_b2),
                  "12b-3b eval #1 same-port resize u_g1_buf BUFX1 -> BUFX2");
            (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            check(gdv.replaceMaster(g_g1_buf, gm_b1z),
                  "12b-3b eval #2 port-rename u_g1_buf BUFX2 -> BUFX1Z");
            (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            tx.rollback();
          }
          gtv.reconcileReclaimedSlots();
          verifyFreshParity(gc_cfg, {},
                            "12b-3b resize+port-rename rollback preserves clocks & BUFX1");

          // 12b-4: Speculative soft-delete + same-name collision inside TrialScope + rollback
          //        must preserve GCLK1/GCLK2 WITHOUT re-attaching!
          {
            ieco::ScopedCallbackPause pause(gc_sess.eventBus());
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_g1_buf, 1));
            check(gdv.destroyInst(g_g1_buf), "12b-4 destroy u_g1_buf");
            const ieco::InstId repl = gdv.createInst("u_g1_buf", gm_b2, {16000, 0});
            check(repl != ieco::kInvalidId, "12b-4 create colliding u_g1_buf");
            (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            tx.rollback();
          }
          gtv.reconcileReclaimedSlots();
          verifyFreshParity(gc_cfg, {},
                            "12b-4 speculative clock-def collision rollback preserves clocks");

          // 12b-5: Pin-level clock latency (Sdc::clk_latency_pins_ + clock-specific entry) on a
          //        deleted instance must stay UAF-free across both speculative trial & permanent
          //        deletion, followed by further pin-latency queries/writes!
          {
            const ieco::PinId g_uff2_ck = gdv.findInstPin(g_uff2, "CK");
            gtv.setClockLatencyOffset(g_uff3_ck, 25e-12f);
            gtv.updateIncremental();
            // Speculative trial soft-delete + full eval + rollback
            {
              ieco::ScopedCallbackPause pause(gc_sess.eventBus());
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_uff3, 1));
              check(gdv.destroyInst(g_uff3), "12b-5 trial delete pin-latency inst u_unrel_ff3");
              (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
              tx.rollback();
            }
            gtv.reconcileReclaimedSlots();
            gtv.updateIncremental();
            // Permanent deletion of pin-latency inst + subsequent pin-latency mutation on another pin
            {
              ieco::EcoTransaction outer_restore(gdv);
              check(gdv.destroyInst(g_uff3), "12b-5 permanent delete u_unrel_ff3");
              gtv.updateIncremental();
              gtv.setClockLatencyOffset(g_uff2_ck, 15e-12f);
              gtv.updateIncremental();
              check(!gtv.findPathEnds(ieco::CornerMode::kLate, 8).empty(),
                    "12b-5 OpenSTA healthy after deleting pin-latency inst");
              gtv.clearClockLatencyOffsets();
              outer_restore.rollback();
            }
            check(gtv.attachFromOpenSta(gc_cfg), "12b-5 re-attach after permanent pin-latency delete");
            gtv.updateIncremental();
          }

          // 12b-6: Permanent port-renaming replacement of clock-def inst (BUFX1/Y -> BUFX1Z/Z)
          {
            ieco::EcoTransaction outer_restore(gdv);
            check(gdv.replaceMaster(g_g1_buf, gm_b1z), "12b-6 port-rename u_g1_buf -> BUFX1Z");
            gtv.updateIncremental();
            const auto ends_after_ren = gtv.findPathEnds(ieco::CornerMode::kLate, 8);
            check(!ends_after_ren.empty(), "12b-6 OpenSTA healthy after clock-def port-rename");
            outer_restore.rollback();
          }
          check(gtv.attachFromOpenSta(gc_cfg), "12b-6 re-attach after clock-def port-rename");
          gtv.updateIncremental();

          // 12b-7: Nested TrialScope where inner commit #1 deletes clock-def inst (u_g1_buf),
          //        inner scope #2 opens (triggering beginTrialScope -> runIncrementalUpdateImpl),
          //        then outer rolls back -> GCLK1/GCLK2 must NOT be permanently deleted!
          {
            const ieco::PinId g2_d_pin = gdv.findInstPin(gdv.findInst("u_g2_cap"), "D");
            const float pre_g2_slk = gtv.pinWorstSlack(g2_d_pin, ieco::CornerMode::kLate);
            {
              ieco::EcoTransaction outer_tx(gdv);
              ieco::TimingView::TrialScope outer_scope(
                  gtv, std::span<const ieco::InstId>(&g_g1_buf, 1));
              {
                ieco::EcoTransaction inner_tx(gdv);
                ieco::TimingView::TrialScope inner_scope(
                    gtv, std::span<const ieco::InstId>(&g_g1_buf, 1));
                check(gdv.destroyInst(g_g1_buf), "12b-7 inner destroy clock-def u_g1_buf");
                (void)inner_scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
                inner_tx.commit();
              }
              {
                ieco::EcoTransaction inner_tx2(gdv);
                ieco::TimingView::TrialScope inner_scope2(
                    gtv, std::span<const ieco::InstId>(&g_ubuf, 1));
                check(gdv.replaceMaster(g_ubuf, gm_b2), "12b-7 second inner scope resize");
                (void)inner_scope2.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
                inner_tx2.rollback();
              }
              outer_tx.rollback();
            }
            gtv.updateIncremental();
            check(std::abs(gtv.pinWorstSlack(g2_d_pin, ieco::CornerMode::kLate) - pre_g2_slk) <
                      1e-13f,
                  "12b-7 nested inner commit + 2nd inner scope + outer rollback must preserve GCLK1/GCLK2");
          }
          verifyFreshParity(gc_cfg, {}, "12b restored baseline parity");
        }

        // 12c. Repeated genclk-fanin insert/remove through TrialScope rollback & commit
        //      (exercising reclaimed slots and EdgeId reuse across iterations).
        {
          const auto base_m = gtv.globalMetrics();
          for (int it = 0; it < 4; ++it) {
            ieco::ScopedCallbackPause pause(gc_sess.eventBus());
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
            const auto ins =
                gdv.insertBuffer(g_n_sck_a, std::span<const ieco::PinId>(&g_pad_a, 1), gm_b2);
            check(ins.ok(), "12c trial insertBuffer on SPI_SCK fanin failed");
            gtv.markDirtyNet(g_n_sck_a);
            gtv.markDirtyNet(ins.output_net);
            const auto det = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(det.actual_accuracy == ieco::TrialAccuracy::kFullIncremental,
                  "12c genclk-fanin structural trial must promote to kFullIncremental");
            if (it < 3) {
              tx.rollback();
            } else {
              tx.commit();
            }
          }
          gtv.reconcileReclaimedSlots();
          verifyFreshParity(gc_cfg, {}, "12c repeated genclk trial rollbacks + commit parity");
          // Remove the committed buffer to restore baseline
          const ieco::NetId cur_pad_net = gdv.pinNet(g_pad_a);
          const ieco::PinId cur_drv_pin = gdv.netDriverPin(cur_pad_net);
          check(gdv.removeBuffer(gdv.pinInst(cur_drv_pin)), "12c cleanup committed buffer");
          gtv.updateIncremental();
          check(std::abs(gtv.globalMetrics().setup_wns - base_m.setup_wns) < 1e-12f,
                "12c baseline restored cleanly");
        }

        // 12d. Same-frame local resize (#1 -> kLocalProjection) followed by genclk-fanin edit
        //      (#2 -> promotes to kFullIncremental), then rollback with zero drift.
        {
          const float pre_arr =
              gtv.pinArrival(g_uff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          {
            ieco::ScopedCallbackPause pause(gc_sess.eventBus());
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_ubuf, 1));
            check(gdv.replaceMaster(g_ubuf, gm_b2), "12d eval #1 unrelated resize");
            const auto r1 = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(r1.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                  "12d eval #1 must stay kLocalProjection");
            const auto ins =
                gdv.insertBuffer(g_n_sck_a, std::span<const ieco::PinId>(&g_pad_a, 1), gm_b2);
            check(ins.ok(), "12d eval #2 genclk-fanin insertBuffer");
            gtv.markDirtyNet(g_n_sck_a);
            gtv.markDirtyNet(ins.output_net);
            const auto r2 = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(r2.actual_accuracy == ieco::TrialAccuracy::kFullIncremental,
                  "12d eval #2 must promote to kFullIncremental");
            tx.rollback();
          }
          gtv.updateIncremental();
          const float post_arr =
              gtv.pinArrival(g_uff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          check(std::abs(post_arr - pre_arr) < 1e-13f,
                "12d same-frame local->genclk-full rollback must leave zero drift");
        }

        // 12e. Propagated generated-clock (SDC-only set_propagated_clock, propagate_all_clocks=false):
        //      (1) RC-only TrialScope + tx.rollback() restores pre-trial parasitics & slack bit-exact;
        //      (2) moveInst + RC TrialScope rollback & commit both work cleanly;
        //      (3) Sibling-load capacitance change on n_sck_a updates SPI_SCK insertion delay!
        {
          ieco::OpenStaAttachConfig prop_cfg = gc_cfg;
          prop_cfg.sdc_path = gc_sdc_prop.string();
          prop_cfg.propagate_all_clocks = false;
          check(gtv.attachFromOpenSta(prop_cfg), "12e attach SDC-propagated genclk");
          gtv.updateIncremental();
          ieco::PinId mosi_port = ieco::kInvalidId;
          for (ieco::PinId pid : gdv.netPins(gdv.findNet("spi_mosi"))) {
            if (gdv.pinIsIoPort(pid)) mosi_port = pid;
          }
          check(mosi_port != ieco::kInvalidId, "12e locate spi_mosi output port");
          const float pre_mosi_slk = gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate);
          const float pre_sck_cap = gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate);
          const auto pre_g = gtv.groupMetrics();

          ieco::NetRcTree sck_rc;
          sck_rc.net = g_n_sck_a;
          sck_rc.node_pins = {gdv.findInstPin(g_sck_drv, "Y"), ieco::kInvalidId, g_pad_a};
          sck_rc.node_cap_f = {0.0, 40e-15, 40e-15};
          sck_rc.segments = {{0, 1, 1500.0, 20e-15}, {1, 2, 1500.0, 20e-15}};

          // 12e-1: Pure RC-only TrialScope + tx.rollback() must NOT retain speculative parasitics!
          {
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
            gtv.setNetRcTree(sck_rc);
            const auto det = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            check(det.valid, "12e-1 RC-only propagated genclk trial must be valid");
            const float trial_mosi_slk = gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate);
            check(std::abs(trial_mosi_slk - pre_mosi_slk) > 50e-12f,
                  "12e-1 speculative RC must shift spi_mosi setup slack inside trial");
            tx.rollback();
          }
          gtv.updateIncremental();
          check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - pre_mosi_slk) <
                    1e-13f &&
                    std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) - pre_sck_cap) <
                        1e-18f,
                "12e-1 RC-only TrialScope rollback must restore pre-trial parasitics & slack");
          verifyFreshParity(prop_cfg, {}, "12e-1 RC-only TrialScope rollback parity");

          // 12e-1b: Evaluated RC trial followed by a SECOND dirty RC edit + rollback must NOT
          //         retain the second speculative RC!
          {
            ieco::NetRcTree sck_rc_2 = sck_rc;
            sck_rc_2.node_cap_f = {0.0, 90e-15, 90e-15};
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
            gtv.setNetRcTree(sck_rc);
            (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            gtv.setNetRcTree(sck_rc_2);  // leaves rc_dirty_ == 1 right before rollback
            tx.rollback();
          }
          gtv.updateIncremental();
          check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - pre_mosi_slk) <
                    1e-13f &&
                    std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) - pre_sck_cap) <
                        1e-18f,
                "12e-1b evaluated RC trial + second dirty RC edit + rollback must restore baseline");

          // 12e-1c: SPEF-only baseline rollback must preserve SPEF parasitics on n_sck_a!
          {
            const auto gc_spef = work_dir / "genclk_sck.spef";
            writeText(gc_spef, R"SPEF(*SPEF "IEEE 1481-1998"
*DESIGN "genclk_top"
*DATE "2026"
*VENDOR "ieco"
*PROGRAM "test"
*VERSION "1.0"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1.0 PS
*C_UNIT 1.0 PF
*R_UNIT 1.0 OHM
*L_UNIT 1.0 UH

*D_NET n_sck_a 0.120
*CONN
*I u_sck_drv:Y O
*I u_spi_sck_pad:A I
*CAP
1 u_sck_drv:Y 0.040
2 n_sck_a:1 0.040
3 u_spi_sck_pad:A 0.040
*RES
1 u_sck_drv:Y n_sck_a:1 1200.0
2 n_sck_a:1 u_spi_sck_pad:A 1200.0
*END
)SPEF");
            // Part 1: single-corner (kLate-only) SPEF + dual-corner speculative setNetRcTree rollback
            // must restore kLate SPEF AND clear kEarly back to pin-only cap (0.010pF).
            const float pre_pad_arr =
                gtv.pinArrival(g_pad_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const float pre_sck_cap_e = gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kEarly);
            check(gtv.readSpef(gc_spef.string(), ieco::CornerMode::kLate),
                  "12e-1c readSpef kLate genclk_sck.spef");
            gtv.updateIncremental();
            const float spef_late_only_cap = gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate);
            const float spef_late_pad_arr =
                gtv.pinArrival(g_pad_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            check(spef_late_only_cap > 0.10e-12f && (spef_late_pad_arr - pre_pad_arr) > 100e-12f,
                  "12e-1c kLate-only SPEF must shift late cap & u_spi_sck_pad/A arrival");
            {
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
              ieco::NetRcTree light_sck;
              light_sck.net = g_n_sck_a;
              light_sck.node_pins = {gdv.findInstPin(g_sck_drv, "Y"), g_pad_a};
              light_sck.node_cap_f = {0.0, 20e-15};
              light_sck.segments = {{0, 1, 50.0, 10e-15}};
              gtv.setNetRcTree(light_sck);
              (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
              tx.rollback();
            }
            gtv.updateIncremental();
            check(std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) -
                           spef_late_only_cap) < 1e-18f &&
                      std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kEarly) -
                               pre_sck_cap_e) < 1e-18f &&
                      std::abs(gtv.pinArrival(g_pad_a, ieco::CornerMode::kLate,
                                              ieco::RiseFall::kRise) -
                               spef_late_pad_arr) < 1e-13f,
                  "12e-1c mixed kLate-SPEF / empty-kEarly rollback must restore both corners");

            // Part 2: dual-corner SPEF (kLate + kEarly) shifts spi_mosi setup slack (capture clock
            // uses early/min scene) and TrialScope rollback restores BOTH corners & slack bit-exact.
            check(gtv.readSpef(gc_spef.string(), ieco::CornerMode::kEarly),
                  "12e-1c readSpef kEarly genclk_sck.spef");
            gtv.updateIncremental();
            const float spef_mosi_slk = gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate);
            const float spef_sck_cap = gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate);
            const float spef_sck_cap_e = gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kEarly);
            check(std::abs(spef_mosi_slk - pre_mosi_slk) > 40e-12f && spef_sck_cap > 0.10e-12f &&
                      spef_sck_cap_e > 0.10e-12f,
                  "12e-1c dual-corner SPEF must load onto n_sck_a and shift spi_mosi slack");
            {
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
              ieco::NetRcTree light_sck;
              light_sck.net = g_n_sck_a;
              light_sck.node_pins = {gdv.findInstPin(g_sck_drv, "Y"), g_pad_a};
              light_sck.node_cap_f = {0.0, 1e-15};
              light_sck.segments = {{0, 1, 10.0, 1e-15}};
              gtv.setNetRcTree(light_sck);
              (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
              tx.rollback();
            }
            gtv.updateIncremental();
            check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - spef_mosi_slk) <
                      1e-13f &&
                      std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) - spef_sck_cap) <
                          1e-18f &&
                      std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kEarly) -
                               spef_sck_cap_e) < 1e-18f,
                  "12e-1c dual-corner SPEF-only baseline rollback must restore parasitics & slack");

            // 12e-1d: Structural trial (insertBuffer + rollback) AND port-renaming trial
            //         (BUFX1 -> BUFX1Z + rollback) on SPEF-backed net must preserve SPEF PiElmore!
            {
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
              const auto ins =
                  gdv.insertBuffer(g_n_sck_a, std::span<const ieco::PinId>(&g_pad_a, 1), gm_b2);
              check(ins.ok(), "12e-1d structural insertBuffer on SPEF net");
              (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
              tx.rollback();
            }
            gtv.updateIncremental();
            check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - spef_mosi_slk) <
                      1e-13f &&
                      std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) - spef_sck_cap) <
                          1e-18f,
                  "12e-1d structural trial rollback on SPEF net must restore SPEF PiElmore");
            {
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
              check(gdv.replaceMaster(g_sck_drv, gm_b1z),
                    "12e-1d port-rename u_sck_drv -> BUFX1Z on SPEF net");
              (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
              tx.rollback();
            }
            gtv.updateIncremental();
            check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - spef_mosi_slk) <
                      1e-13f &&
                      std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) - spef_sck_cap) <
                          1e-18f,
                  "12e-1d port-rename trial rollback on SPEF net must restore SPEF PiElmore");

            // Re-attach clean prop_cfg without SPEF for subsequent sub-checks
            check(gtv.attachFromOpenSta(prop_cfg), "12e-1c re-attach prop_cfg");
            gtv.updateIncremental();

            // 12e-1e: Evaluated pure RC-only TrialScope + tx.commit() MUST keep committed RC,
            //         and nested RC-only inner commit + outer rollback must restore baseline!
            {
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
              gtv.setNetRcTree(sck_rc);
              (void)scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
              tx.commit();
            }
            gtv.updateIncremental();
            check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - pre_mosi_slk) >
                      50e-12f &&
                      gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) > 0.10e-12f,
                  "12e-1e evaluated pure RC-only TrialScope + tx.commit() must retain RC");
            verifyFreshParity(prop_cfg, {{g_n_sck_a, sck_rc}},
                              "12e-1e pure RC-only TrialScope commit parity");
            gtv.clearNetParasitics(g_n_sck_a);
            gtv.updateIncremental();
            {
              ieco::EcoTransaction outer_tx(gdv);
              ieco::TimingView::TrialScope outer_scope(
                  gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
              {
                ieco::EcoTransaction inner_tx(gdv);
                ieco::TimingView::TrialScope inner_scope(
                    gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
                gtv.setNetRcTree(sck_rc);
                (void)inner_scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
                inner_tx.commit();
              }
              outer_tx.rollback();
            }
            gtv.updateIncremental();
            check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - pre_mosi_slk) <
                      1e-13f &&
                      std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) - pre_sck_cap) <
                          1e-18f,
                  "12e-1e nested RC-only inner commit + outer rollback must restore baseline");
          }

          // 12e-2: moveInst + RC TrialScope rollback & commit
          const ieco::PointDbu orig_sck_loc = gdv.instLocation(g_sck_drv);
          {
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
            check(gdv.moveInst(g_sck_drv, {orig_sck_loc.x + 400, orig_sck_loc.y}, ieco::Orient::kN),
                  "12e-2 moveInst for rollback");
            gtv.setNetRcTree(sck_rc);
            const auto det = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            check(det.valid, "12e-2 moveInst + RC rollback trial valid");
            tx.rollback();
          }
          gtv.updateIncremental();
          check(std::abs(gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate) - pre_mosi_slk) <
                    1e-13f,
                "12e-2 moveInst + RC rollback must restore pre-trial slack");
          {
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
            check(gdv.moveInst(g_sck_drv, {orig_sck_loc.x + 400, orig_sck_loc.y}, ieco::Orient::kN),
                  "12e-2 moveInst for commit");
            gtv.setNetRcTree(sck_rc);
            const auto det = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            check(det.valid, "12e-2 moveInst + RC commit trial valid");
            tx.commit();
          }
          gtv.updateIncremental();
          const float post_mosi_slk = gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate);
          const auto post_g = gtv.groupMetrics();
          check(std::abs(post_mosi_slk - pre_mosi_slk) > 50e-12f &&
                    std::abs(post_g.io.raw_setup_wns - pre_g.io.raw_setup_wns) > 50e-12f,
                "12e-2 committed RC on propagated SPI_SCK source net must shift spi_mosi slack");
          verifyFreshParity(prop_cfg, {{g_n_sck_a, sck_rc}},
                            "12e-2 propagated genclk moveInst + RC commit parity");
          gtv.clearNetParasitics(g_n_sck_a);
          check(gdv.moveInst(g_sck_drv, orig_sck_loc, ieco::Orient::kN), "12e-2 restore loc");
          gtv.updateIncremental();

          // 12e-3: Propagated sibling-load capacitance change on n_sck_a (side load NOT in
          //        SPI_SCK fanin cone itself) must invalidate SPI_SCK insertion delay!
          {
            const ieco::InstId sib = gdv.createInst("u_sck_sib", gm_b1, {6000, 0});
            check(sib != ieco::kInvalidId, "12e-3 create sibling load on n_sck_a");
            check(gdv.connectPin(gdv.findInstPin(sib, "A"), g_n_sck_a),
                  "12e-3 connect sibling load to n_sck_a");
            gtv.updateIncremental();
            const float slk_b1 = gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate);
            {
              ieco::EcoTransaction tx(gdv);
              ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&sib, 1));
              check(gdv.replaceMaster(sib, gm_b2), "12e-3 resize sibling BUFX1 -> BUFX2");
              const auto det = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
              check(det.actual_accuracy == ieco::TrialAccuracy::kFullIncremental,
                    "12e-3 sibling load cap change on propagated genclk net must promote to full");
              tx.commit();
            }
            gtv.updateIncremental();
            const float slk_b2 = gtv.pinWorstSlack(mosi_port, ieco::CornerMode::kLate);
            check(std::abs(slk_b2 - slk_b1) > 3e-12f,
                  "12e-3 sibling load cap increase on n_sck_a must shift spi_mosi setup slack");
            verifyFreshParity(prop_cfg, {}, "12e-3 propagated sibling-load cap change parity");
            check(gdv.destroyInst(sib), "12e-3 cleanup sibling load");
            gtv.updateIncremental();
          }
        }

        // 12f. Dual-mode (min_sdc_path) where generated clock exists ONLY in hold SDC.
        {
          ieco::OpenStaAttachConfig dm_cfg = gc_cfg;
          dm_cfg.sdc_path = gc_sdc_setup_nogen.string();
          dm_cfg.min_sdc_path = gc_sdc_prop.string();
          check(gtv.attachFromOpenSta(dm_cfg), "12f attach dual-mode hold-only genclk");
          gtv.updateIncremental();
          const auto ins =
              gdv.insertBuffer(g_n_sck_a, std::span<const ieco::PinId>(&g_pad_a, 1), gm_b2);
          check(ins.ok(), "12f insertBuffer on hold-only genclk source");
          verifyFreshParity(dm_cfg, {}, "12f dual-mode hold-only genclk parity");
          check(gdv.removeBuffer(ins.buffer), "12f cleanup buffer");
        }

        // Re-attach base genclk SDC for 12g-12j
        check(gtv.attachFromOpenSta(gc_cfg), "12g re-attach base genclk SDC");
        gtv.updateIncremental();

        // 12g. Cascaded generated clocks (GCLK1 -> GCLK2) with inferred master:
        //      (1) Split disconnect -> updateIncremental() (unresolved master!) -> reconnect clk_b
        //          -> updateIncremental() must recover BOTH GCLK1 (1400ps) & GCLK2 (2800ps);
        //      (2) Paused-callback equal-cardinality clock-net swap inside TrialScope marking ONLY
        //          affected clock nets dirty must synchronize & roll back cleanly!
        {
          const ieco::PinId src_a = gdv.findInstPin(g_src_buf, "A");
          const ieco::NetId n_clk = gdv.findNet("clk");
          const ieco::NetId n_clk_b = gdv.findNet("clk_b");
          const ieco::PinId g2_d = gdv.findInstPin(gdv.findInst("u_g2_cap"), "D");
          const float slk_before = gtv.pinWorstSlack(g2_d, ieco::CornerMode::kLate);

          // 12g-1: Split across two separate updateIncremental() calls
          check(gdv.disconnectPin(src_a), "12g-1 disconnect u_src_buf/A from clk");
          gtv.updateIncremental();
          verifyFreshParity(gc_cfg, {}, "12g-1 cascaded GCLK1->GCLK2 unresolved disconnect parity");
          check(gdv.connectPin(src_a, n_clk_b), "12g-1 reconnect u_src_buf/A to clk_b");
          gtv.updateIncremental();
          const float slk_after = gtv.pinWorstSlack(g2_d, ieco::CornerMode::kLate);
          check(std::abs((slk_after - slk_before) - 1200e-12f) < 5e-12f,
                "12g-1 split-update rewire GCLK1->GCLK2 clk->clk_b must shift GCLK2 period by +1200ps");
          verifyFreshParity(gc_cfg, {}, "12g-1 cascaded GCLK1->GCLK2 split-update recovery parity");
          check(gdv.disconnectPin(src_a), "12g-1 restore disconnect u_src_buf/A");
          check(gdv.connectPin(src_a, n_clk), "12g-1 restore connect u_src_buf/A to clk");
          verifyFreshParity(gc_cfg, {}, "12g-1 cascaded GCLK1->GCLK2 restore clk parity");

          // 12g-2: Equal-cardinality clock-net swap inside paused-callback TrialScope
          //        First place u_unrel_ff3/CK on clk_b, then swap u_src_buf/A <-> u_unrel_ff3/CK
          //        so BOTH clk and clk_b keep unchanged pin counts, marking ONLY the nets dirty!
          check(gdv.disconnectPin(g_uff3_ck) && gdv.connectPin(g_uff3_ck, n_clk_b),
                "12g-2 place u_unrel_ff3/CK on clk_b");
          gtv.updateIncremental();
          const float slk_pre_swap = gtv.pinWorstSlack(g2_d, ieco::CornerMode::kLate);
          {
            ieco::ScopedCallbackPause pause(gc_sess.eventBus());
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_ubuf, 1));
            check(gdv.disconnectPin(src_a) && gdv.disconnectPin(g_uff3_ck) &&
                      gdv.connectPin(src_a, n_clk_b) && gdv.connectPin(g_uff3_ck, n_clk),
                  "12g-2 equal-cardinality clock-net swap");
            gtv.markDirtyNet(n_clk);
            gtv.markDirtyNet(n_clk_b);
            const auto det = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(det.actual_accuracy == ieco::TrialAccuracy::kFullIncremental,
                  "12g-2 equal-cardinality clock-net swap must promote to full timing");
            const float slk_trial = gtv.pinWorstSlack(g2_d, ieco::CornerMode::kLate);
            check(std::abs((slk_trial - slk_pre_swap) - 1200e-12f) < 5e-12f,
                  "12g-2 paused equal-cardinality clock-net swap must shift GCLK2 period by +1200ps");
            tx.rollback();
          }
          gtv.updateIncremental();
          check(std::abs(gtv.pinWorstSlack(g2_d, ieco::CornerMode::kLate) - slk_pre_swap) < 1e-13f,
                "12g-2 equal-cardinality clock-net swap rollback must restore baseline slack");
          verifyFreshParity(gc_cfg, {}, "12g-2 equal-cardinality clock-net swap rollback parity");
          check(gdv.disconnectPin(g_uff3_ck) && gdv.connectPin(g_uff3_ck, n_clk),
                "12g-2 restore u_unrel_ff3/CK to clk");
          gtv.updateIncremental();

          // 12g-3: Rewire immediately after setPropagatedClock() (before timing refresh) must
          //        still trigger master reinference and match fresh OpenSTA!
          {
            gtv.setPropagatedClock(true);
            // Deliberately do NOT call updateIncremental() before rewiring!
            check(gdv.disconnectPin(src_a) && gdv.connectPin(src_a, n_clk_b),
                  "12g-3 rewire u_src_buf/A immediately after setPropagatedClock");
            gtv.updateIncremental();
            ieco::OpenStaAttachConfig prop_all_cfg = gc_cfg;
            prop_all_cfg.propagate_all_clocks = true;
            verifyFreshParity(prop_all_cfg, {},
                              "12g-3 rewire after setPropagatedClock before refresh parity");
            check(gdv.disconnectPin(src_a) && gdv.connectPin(src_a, n_clk),
                  "12g-3 restore u_src_buf/A to clk");
            gtv.setPropagatedClock(false);
            gtv.updateIncremental();
          }
        }

        // 12h. Connect-only new driver to >64-pin (70-pin) protected load net (no 64-pin cutoff).
        {
          std::vector<ieco::InstId> dummy_loads;
          dummy_loads.reserve(70);
          for (int i = 0; i < 70; ++i) {
            const ieco::InstId d = gdv.createInst(
                "u_gc_load_" + std::to_string(i), gm_b1, {2000 + i * 200, 4000});
            check(d != ieco::kInvalidId, "12h create dummy load");
            check(gdv.connectPin(gdv.findInstPin(d, "A"), g_n_sck_a),
                  "12h connect dummy load to n_sck_a");
            dummy_loads.push_back(d);
          }
          gtv.updateIncremental();
          // Disconnect existing driver first, update so n_sck_a is floating, then connect-only a
          // new driver to the 71-load protected net and verify fresh-STA parity!
          const ieco::PinId sck_y = gdv.findInstPin(g_sck_drv, "Y");
          check(gdv.disconnectPin(sck_y), "12h disconnect n_sck_a driver");
          gtv.updateIncremental();
          check(gdv.connectPin(sck_y, g_n_sck_a), "12h connect-only driver to 71-load net");
          verifyFreshParity(gc_cfg, {}, "12h connect-only driver on 71-load protected net parity");
          for (ieco::InstId d : dummy_loads) {
            check(gdv.destroyInst(d), "12h destroy dummy load");
          }
          gtv.updateIncremental();
        }

        // 12i. Nested TrialScope: outer unevaluated scope + inner scope commits genclk edit +
        //      updateIncremental() + outer exits -> outer must NOT restore stale pre-inner metrics.
        {
          const ieco::InstId mosi_buf = gdv.findInst("u_mosi_buf");
          const auto pre_m = gtv.globalMetrics();
          ieco::InstId committed_buf = ieco::kInvalidId;
          {
            ieco::EcoTransaction outer_tx(gdv);
            ieco::TimingView::TrialScope outer_scope(
                gtv, std::span<const ieco::InstId>(&g_ubuf, 1));
            {
              ieco::EcoTransaction inner_tx(gdv);
              ieco::TimingView::TrialScope inner_scope(
                  gtv, std::span<const ieco::InstId>(&g_sck_drv, 1));
              check(gdv.replaceMaster(mosi_buf, gm_b2), "12i inner resize u_mosi_buf");
              const auto ins = gdv.insertBuffer(
                  g_n_sck_a, std::span<const ieco::PinId>(&g_pad_a, 1), gm_b2);
              check(ins.ok(), "12i inner insertBuffer on SPI_SCK fanin");
              committed_buf = ins.buffer;
              (void)inner_scope.evaluateTrial();
              inner_tx.commit();
            }
            gtv.updateIncremental();
            outer_tx.commit();
          }
          const auto after_nested = gtv.globalMetrics();
          check(std::abs(after_nested.setup_wns - pre_m.setup_wns) > 1e-12f ||
                    gtv.groupMetrics().io.raw_setup_wns != pre_m.setup_wns,
                "12i nested commit metrics preserved");
          verifyFreshParity(gc_cfg, {}, "12i nested outer exit after inner genclk commit parity");
          check(gdv.removeBuffer(committed_buf), "12i cleanup buffer");
          check(gdv.replaceMaster(mosi_buf, gm_b1), "12i restore u_mosi_buf");
          gtv.updateIncremental();
        }

        // 12j. Fast-path preservation WITH generated clocks: 100 unrelated resize rollbacks and
        //      unrelated FF/CK disconnect on primary clk retain kLocalProjection & zero drift.
        {
          const float base_arr =
              gtv.pinArrival(g_uff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          for (int t = 0; t < 100; ++t) {
            ieco::EcoTransaction tx(gdv);
            ieco::TimingView::TrialScope scope(gtv, std::span<const ieco::InstId>(&g_ubuf, 1));
            check(gdv.replaceMaster(g_ubuf, gm_b2), "12j unrelated resize");
            const auto det = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(det.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                  "12j unrelated resize on genclk design must retain kLocalProjection");
            tx.rollback();
          }
          check(std::abs(gtv.pinArrival(g_uff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                         base_arr) < 1e-13f,
                "12j 100 unrelated resize rollbacks must leave zero drift");

          // Disconnect unrelated FF/CK on primary clk under ideal clocks -> no genclk corruption
          check(gdv.disconnectPin(g_uff3_ck), "12j disconnect unrelated u_unrel_ff3/CK");
          verifyFreshParity(gc_cfg, {}, "12j unrelated FF/CK disconnect parity");
          check(gdv.connectPin(g_uff3_ck, gdv.findNet("clk")), "12j reconnect u_unrel_ff3/CK");
          verifyFreshParity(gc_cfg, {}, "12j unrelated FF/CK reconnect parity");
        }

        gc_sess.flushAllAndDetach();
        std::cout << "[GENCLK] All 10 generated-clock P0/P1/P2 regressions PASSED!\n";
      }

      // ------------------------------------------------------------------
      // Test 12 (IECO-12): Incremental DRV set maintenance on >= 34-pin HFN nets
      // ------------------------------------------------------------------
      {
        const fs::path hfn_dir = work_dir / "hfn_drv_parity";
        fs::create_directories(hfn_dir);
        const fs::path hfn_lef = hfn_dir / "hfn.lef";
        const fs::path hfn_lib = hfn_dir / "hfn.lib";
        const fs::path hfn_sdc = hfn_dir / "hfn.sdc";
        const fs::path hfn_def = hfn_dir / "hfn.def";

        writeText(hfn_lef, R"LEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
SITE CoreSite CLASS CORE ; SIZE 0.200 BY 2.000 ; END CoreSite
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.400 ; WIDTH 0.200 ; END M1
MACRO BUFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 2.000 ; SYMMETRY X Y ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.5 0.15 1.5 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.5 0.35 1.5 ; END END Y
END BUFX1
MACRO BUFX2
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.800 BY 2.000 ; SYMMETRY X Y ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.5 0.15 1.5 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.5 0.75 1.5 ; END END Y
END BUFX2
MACRO BUFX1_VT
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 2.000 ; SYMMETRY X Y ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.5 0.15 1.5 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.5 0.35 1.5 ; END END Y
END BUFX1_VT
MACRO DFFX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.200 BY 2.000 ; SYMMETRY X Y ; SITE CoreSite ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.1 0.5 0.2 1.5 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.5 0.4 1.5 ; END END D
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.9 0.5 1.0 1.5 ; END END Q
END DFFX1
END LIBRARY
)LEF");

        writeText(hfn_lib, R"LIB(library(hfn_drv_lib) {
  delay_model : table_lookup ;
  time_unit : "1ps" ;
  voltage_unit : "1V" ;
  current_unit : "1mA" ;
  capacitive_load_unit(1, pf) ;
  pulling_resistance_unit : "1kohm" ;
  nom_process : 1.0 ;
  nom_temperature : 25.0 ;
  nom_voltage : 1.0 ;
  default_max_transition : 100.0 ;
  slew_lower_threshold_pct_rise : 20 ;
  slew_upper_threshold_pct_rise : 80 ;
  slew_lower_threshold_pct_fall : 20 ;
  slew_upper_threshold_pct_fall : 80 ;
  input_threshold_pct_rise : 50 ;
  input_threshold_pct_fall : 50 ;
  output_threshold_pct_rise : 50 ;
  output_threshold_pct_fall : 50 ;
  lu_table_template(t2x2) {
    variable_1 : input_net_transition ;
    variable_2 : total_output_net_capacitance ;
    index_1 ("10.0, 200.0") ;
    index_2 ("0.01, 0.50") ;
  }
  lu_table_template(c2x2) {
    variable_1 : constrained_pin_transition ;
    variable_2 : related_pin_transition ;
    index_1 ("10.0, 200.0") ;
    index_2 ("10.0, 200.0") ;
  }
  cell(BUFX1) {
    area : 1.0 ;
    pin(A) { direction : input ; capacitance : 0.005 ; max_transition : 90.0 ; }
    pin(Y) {
      direction : output ;
      function : "A" ;
      max_capacitance : 0.150 ;
      max_fanout : 40.0 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("20.0, 140.0", "55.0, 200.0") ; }
        cell_fall(t2x2) { values("20.0, 140.0", "55.0, 200.0") ; }
        rise_transition(t2x2) { values("15.0, 220.0", "50.0, 280.0") ; }
        fall_transition(t2x2) { values("15.0, 220.0", "50.0, 280.0") ; }
      }
    }
  }
  cell(BUFX1_VT) {
    area : 1.0 ;
    pin(A) { direction : input ; capacitance : 0.005 ; max_transition : 90.0 ; }
    pin(Y) {
      direction : output ;
      function : "A" ;
      max_capacitance : 0.200 ;
      max_fanout : 40.0 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("16.0, 110.0", "45.0, 160.0") ; }
        cell_fall(t2x2) { values("16.0, 110.0", "45.0, 160.0") ; }
        rise_transition(t2x2) { values("12.0, 180.0", "40.0, 230.0") ; }
        fall_transition(t2x2) { values("12.0, 180.0", "40.0, 230.0") ; }
      }
    }
  }
  cell(BUFX2) {
    area : 2.0 ;
    pin(A) { direction : input ; capacitance : 0.012 ; max_transition : 90.0 ; }
    pin(Y) {
      direction : output ;
      function : "A" ;
      max_capacitance : 0.600 ;
      max_fanout : 64.0 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("10.0, 35.0", "22.0, 60.0") ; }
        cell_fall(t2x2) { values("10.0, 35.0", "22.0, 60.0") ; }
        rise_transition(t2x2) { values("8.0, 45.0", "16.0, 75.0") ; }
        fall_transition(t2x2) { values("8.0, 45.0", "16.0, 75.0") ; }
      }
    }
  }
  cell(DFFX1) {
    area : 4.0 ;
    ff(IQ, IQN) { clocked_on : "CK" ; next_state : "D" ; }
    pin(CK) { direction : input ; clock : true ; capacitance : 0.005 ; }
    pin(D) {
      direction : input ;
      capacitance : 0.003 ;
      max_transition : 90.0 ;
      timing() {
        related_pin : "CK" ;
        timing_type : setup_rising ;
        rise_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
        fall_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
      }
      timing() {
        related_pin : "CK" ;
        timing_type : hold_rising ;
        rise_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
        fall_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
      }
    }
    pin(Q) {
      direction : output ;
      function : "IQ" ;
      max_capacitance : 0.500 ;
      timing() {
        related_pin : "CK" ;
        timing_type : rising_edge ;
        cell_rise(t2x2) { values("25.0, 50.0", "35.0, 70.0") ; }
        cell_fall(t2x2) { values("25.0, 50.0", "35.0, 70.0") ; }
        rise_transition(t2x2) { values("12.0, 35.0", "18.0, 45.0") ; }
        fall_transition(t2x2) { values("12.0, 35.0", "18.0, 45.0") ; }
      }
    }
  }
}
)LIB");

        writeText(hfn_sdc, R"SDC(
create_clock -name clk -period 1000.0 [get_ports clk]
set_input_delay -clock clk 10.0 [get_ports din]
set_output_delay -clock clk 10.0 [get_ports dout]
)SDC");

        // Build 48-fanout (49-pin, >= 34 pins) HFN net driving 48 2-stage comb chains +
        // 6000 unrelated background cells so full rebuildDrvViolSets() scans ~12,000+ pins/nets
        // while incremental update touches only the affected HFN & downstream cone.
        constexpr int kHfnFanout = 48;
        constexpr int kBgCells = 6000;
        const int total_comps = 2 + kHfnFanout * 3 + kBgCells + 2;
        const int total_nets = 3 + kHfnFanout * 3 + kBgCells + 1;
        std::ostringstream def_ss;
        def_ss << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\n"
               << "DESIGN hfn_drv_top ;\nUNITS DISTANCE MICRONS 1000 ;\n"
               << "DIEAREA ( 0 0 ) ( 200000 100000 ) ;\n";
        for (int r = 0; r < 40; ++r) {
          def_ss << "ROW r" << r << " CoreSite 0 " << (r * 2000) << " N DO 800 BY 1 STEP 200 0 ;\n";
        }
        def_ss << "COMPONENTS " << total_comps << " ;\n";
        def_ss << "  - u_launch DFFX1 + PLACED ( 0 0 ) N ;\n";
        def_ss << "  - u_hfn_drv BUFX2 + PLACED ( 2000 0 ) N ;\n";
        for (int i = 0; i < kHfnFanout; ++i) {
          def_ss << "  - u_hfn_s" << i << " BUFX1 + PLACED ( " << (4000 + i * 1000) << " 2000 ) N ;\n";
          def_ss << "  - u_hfn_d" << i << " BUFX1 + PLACED ( " << (4000 + i * 1000) << " 4000 ) N ;\n";
          def_ss << "  - u_hfn_ff" << i << " DFFX1 + PLACED ( " << (4000 + i * 1000) << " 6000 ) N ;\n";
        }
        def_ss << "  - u_bg_src DFFX1 + PLACED ( 0 10000 ) N ;\n";
        for (int i = 0; i < kBgCells; ++i) {
          const int row = 10 + (i / 60);
          const int x = 2000 + (i % 60) * 1200;
          def_ss << "  - u_bg_" << i << " BUFX1 + PLACED ( " << x << " " << (row * 2000) << " ) N ;\n";
        }
        def_ss << "  - u_bg_cap DFFX1 + PLACED ( 80000 70000 ) N ;\n";
        def_ss << "END COMPONENTS\n";
        def_ss << "PINS 3 ;\n"
               << "  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;\n"
               << "  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;\n"
               << "  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 90000 70000 ) N ;\n"
               << "END PINS\n";
        def_ss << "NETS " << total_nets << " ;\n";
        def_ss << "  - clk ( PIN clk ) ( u_launch CK ) ( u_bg_src CK ) ( u_bg_cap CK )";
        for (int i = 0; i < kHfnFanout; ++i) def_ss << " ( u_hfn_ff" << i << " CK )";
        def_ss << " + USE CLOCK ;\n";
        def_ss << "  - din ( PIN din ) ( u_launch D ) ( u_bg_src D ) + USE SIGNAL ;\n";
        def_ss << "  - n_launch ( u_launch Q ) ( u_hfn_drv A ) + USE SIGNAL ;\n";
        def_ss << "  - n_hfn ( u_hfn_drv Y )";
        for (int i = 0; i < kHfnFanout; ++i) def_ss << " ( u_hfn_s" << i << " A )";
        def_ss << " + USE SIGNAL ;\n";
        for (int i = 0; i < kHfnFanout; ++i) {
          def_ss << "  - n_s" << i << " ( u_hfn_s" << i << " Y ) ( u_hfn_d" << i << " A ) + USE SIGNAL ;\n";
          def_ss << "  - n_d" << i << " ( u_hfn_d" << i << " Y ) ( u_hfn_ff" << i << " D ) + USE SIGNAL ;\n";
          def_ss << "  - n_q" << i << " ( u_hfn_ff" << i << " Q ) + USE SIGNAL ;\n";
        }
        def_ss << "  - n_bg_0 ( u_bg_src Q ) ( u_bg_0 A ) + USE SIGNAL ;\n";
        for (int i = 0; i + 1 < kBgCells; ++i) {
          def_ss << "  - n_bg_" << (i + 1) << " ( u_bg_" << i << " Y ) ( u_bg_" << (i + 1) << " A ) + USE SIGNAL ;\n";
        }
        def_ss << "  - n_bg_end ( u_bg_" << (kBgCells - 1) << " Y ) ( u_bg_cap D ) + USE SIGNAL ;\n";
        def_ss << "  - dout ( u_bg_cap Q ) ( PIN dout ) + USE SIGNAL ;\n";
        def_ss << "END NETS\nEND DESIGN\n";
        writeText(hfn_def, def_ss.str());

        idb::IdbBuilder hfn_builder;
        std::vector<std::string> hfn_lefs{hfn_lef.string()};
        hfn_builder.buildLef(hfn_lefs);
        hfn_builder.buildDef(hfn_def.string());
        check(dv.attach(hfn_builder.get_def_service()->get_design(),
                        hfn_builder.get_def_service()->get_layout()),
              "hfn_drv_parity attach design failed");
        ieco::OpenStaAttachConfig hfn_cfg;
        hfn_cfg.max_lib_paths = {hfn_lib.string()};
        hfn_cfg.sdc_path = hfn_sdc.string();
        check(tv.attachFromOpenSta(hfn_cfg), "hfn_drv_parity attachFromOpenSta failed");
        tv.updateIncremental();

        const ieco::InstId hfn_drv = dv.findInst("u_hfn_drv");
        const ieco::InstId hfn_s0 = dv.findInst("u_hfn_s0");
        const ieco::MasterId mb1 = dv.findMaster("BUFX1");
        const ieco::MasterId mb1_vt = dv.findMaster("BUFX1_VT");
        const ieco::MasterId mb2 = dv.findMaster("BUFX2");

        auto checkDrvParity = [&](const char* label) -> ieco::TimingMetrics {
          tv.updateIncremental();
          const auto inc_det = tv.globalMetricsDetailed();
          check(inc_det.complete_drv, std::string(label) + ": complete_drv must stay true");
          const auto inc_m = inc_det.metrics;
          tv.rebuildAllDrvSets();
          const auto full_m = tv.globalMetrics();
          check(inc_m.slew_violations == full_m.slew_violations &&
                    inc_m.cap_violations == full_m.cap_violations &&
                    inc_m.fanout_violations == full_m.fanout_violations,
                std::string(label) + ": DRV parity mismatch inc=(" +
                    std::to_string(inc_m.slew_violations) + "," +
                    std::to_string(inc_m.cap_violations) + "," +
                    std::to_string(inc_m.fanout_violations) + ") vs full=(" +
                    std::to_string(full_m.slew_violations) + "," +
                    std::to_string(full_m.cap_violations) + "," +
                    std::to_string(full_m.fanout_violations) + ")");
          return inc_m;
        };

        // 12a. Baseline (BUFX2 driving 48*0.005pF = 0.24pF): 0 DRV violations.
        const auto m_clean = checkDrvParity("hfn baseline clean");
        check(m_clean.slew_violations == 0 && m_clean.cap_violations == 0 &&
                  m_clean.fanout_violations == 0,
              "hfn baseline expected 0 DRVs");

        // 12b. Downsize HFN driver BUFX2 -> BUFX1 on 49-pin net: adds cap, fanout, and slew DRVs
        //      (including downstream slew violations on u_hfn_s*!). Must match full rebuild exactly.
        check(dv.replaceMaster(hfn_drv, mb1), "hfn downsize BUFX1 failed");
        const auto m_viol = checkDrvParity("hfn downsize adds violations");
        check(m_viol.cap_violations >= 1 && m_viol.fanout_violations >= 1 &&
                  m_viol.slew_violations >= kHfnFanout,
              "hfn downsize must produce cap + fanout + >=48 slew violations");

        // 12c. Same-cap VT swap on HFN sink u_hfn_s0 (BUFX1 -> BUFX1_VT) + cap-changing resize
        //      (BUFX1_VT -> BUFX2 -> BUFX1) on the 49-pin net: parity preserved both ways!
        check(dv.replaceMaster(hfn_s0, mb1_vt), "hfn sink same-cap VT swap failed");
        checkDrvParity("hfn sink same-cap VT swap");
        check(dv.replaceMaster(hfn_s0, mb2), "hfn sink upsize failed");
        checkDrvParity("hfn sink cap-changing upsize");
        check(dv.replaceMaster(hfn_s0, mb1), "hfn sink restore failed");
        checkDrvParity("hfn sink restore");

        // 12d. TrialScope kFullIncremental eval + rollback on the 49-pin net must restore exact DRVs.
        {
          ieco::EcoTransaction tx(dv);
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&hfn_drv, 1));
          check(dv.replaceMaster(hfn_drv, mb2), "hfn trial upsize failed");
          const auto tr = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(tr.complete_drv && tr.metrics.slew_violations == 0 &&
                    tr.metrics.cap_violations == 0 && tr.metrics.fanout_violations == 0,
                "hfn TrialScope kFullIncremental must clear all DRVs accurately");
          tx.rollback();
        }
        const auto m_after_rb = checkDrvParity("hfn after TrialScope rollback");
        check(m_after_rb.slew_violations == m_viol.slew_violations &&
                  m_after_rb.cap_violations == m_viol.cap_violations &&
                  m_after_rb.fanout_violations == m_viol.fanout_violations,
              "hfn TrialScope rollback must restore exact pre-trial DRV counts");

        // 12e. Upsize HFN driver BUFX1 -> BUFX2: clears all cap, fanout, and slew violations!
        check(dv.replaceMaster(hfn_drv, mb2), "hfn upsize BUFX2 failed");
        const auto m_cleared = checkDrvParity("hfn upsize clears violations");
        check(m_cleared.slew_violations == 0 && m_cleared.cap_violations == 0 &&
                  m_cleared.fanout_violations == 0,
              "hfn upsize must clear all DRVs");

        // 12f. Micro-benchmark (apples-to-apples): 30x HFN sink edits with incremental DRV
        //      maintenance vs pre-IECO-12 full rebuildDrvViolSets() on every edit.
        constexpr int kBenchIters = 30;
        const auto t_inc0 = std::chrono::steady_clock::now();
        for (int it = 0; it < kBenchIters; ++it) {
          check(dv.replaceMaster(hfn_s0, (it % 2 == 0) ? mb2 : mb1), "bench replaceMaster failed");
          tv.updateIncremental();
          (void)tv.globalMetrics();
        }
        const double inc_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_inc0)
                .count();
        const auto t_full0 = std::chrono::steady_clock::now();
        for (int it = 0; it < kBenchIters; ++it) {
          check(dv.replaceMaster(hfn_s0, (it % 2 == 0) ? mb2 : mb1), "bench full replaceMaster failed");
          tv.updateIncremental();
          tv.rebuildAllDrvSets();
          (void)tv.globalMetrics();
        }
        const double full_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_full0)
                .count();
        const auto t_vt_inc0 = std::chrono::steady_clock::now();
        for (int it = 0; it < kBenchIters; ++it) {
          check(dv.replaceMaster(hfn_s0, (it % 2 == 0) ? mb1_vt : mb1), "bench vt replaceMaster failed");
          tv.updateIncremental();
          (void)tv.globalMetrics();
        }
        const double vt_inc_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_vt_inc0)
                .count();
        const auto t_vt_full0 = std::chrono::steady_clock::now();
        for (int it = 0; it < kBenchIters; ++it) {
          check(dv.replaceMaster(hfn_s0, (it % 2 == 0) ? mb1_vt : mb1), "bench vt full replaceMaster failed");
          tv.updateIncremental();
          tv.rebuildAllDrvSets();
          (void)tv.globalMetrics();
        }
        const double vt_full_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_vt_full0)
                .count();
        std::cout << "[IECO-12 bench] 30x 49-pin HFN cap-changing edit (6000 bg cells): inc="
                  << inc_ms << "ms vs full_rebuild=" << full_ms << "ms (speedup="
                  << (full_ms / std::max(inc_ms, 1e-6)) << "x)\n";
        std::cout << "[IECO-12 bench] 30x 49-pin HFN same-cap VT swap (6000 bg cells): inc="
                  << vt_inc_ms << "ms vs full_rebuild=" << vt_full_ms << "ms (speedup="
                  << (vt_full_ms / std::max(vt_inc_ms, 1e-6)) << "x)\n";
        check(inc_ms < full_ms, "incremental HFN DRV update must be faster than full rebuild");
        check(vt_inc_ms < vt_full_ms, "incremental HFN same-cap VT swap must be faster than full rebuild");
        sess_opensta.flushAllAndDetach();
      }

      // 13-17. Incremental OpenSTA & SPEF integrity regression suite (IECO-01..05):
      //   13 (IECO-01): Generated-clock source-path resize, buffer insert/remove (zero UAF), RC
      //                 edit, CRPR & TrialScope rollback parity vs full updateTiming(true).
      //   14 (IECO-02): set_output_delay with -reference_pin (driver pin) and generated/propagated
      //                 target clock incremental required + endpoint cache parity.
      //   15 (IECO-03): Propagated clock-tree split on SDC-only clock net, combinational clock
      //                 gate (AND2) insert/disconnect, and disconnectPinBefore endpoint parity.
      //   16 (IECO-04): TrialScope rolled-back move-only, pure RC-only, uncommitted RC-only,
      //                 explicitly committed RC-only, and pre-tx-commit order parity.
      //   17 (IECO-05): Full *D_NET and reduced *R_NET SPEF preservation across load cell sizing
      //                 and rolled-back TrialScope RC overwrite / clearNetParasitics.
      {
        const fs::path inc_lef = work_dir / "ieco_01_05.lef";
        const fs::path inc_lib = work_dir / "ieco_01_05.lib";
        writeText(inc_lef, R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
SITE CoreSite
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 0.200 BY 2.000 ;
END CoreSite
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  WIDTH 0.100 ;
END M1
MACRO BUFX1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 0.800 BY 2.000 ;
  SYMMETRY X Y ;
  SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.8 0.2 1.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.6 0.8 0.7 1.2 ; END END Y
END BUFX1
MACRO BUFX2
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.600 BY 2.000 ;
  SYMMETRY X Y ;
  SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.8 0.2 1.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.4 0.8 1.5 1.2 ; END END Y
END BUFX2
MACRO AND2X1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.200 BY 2.000 ;
  SYMMETRY X Y ;
  SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.8 0.2 1.2 ; END END A
  PIN B DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.4 0.8 0.5 1.2 ; END END B
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.0 0.8 1.1 1.2 ; END END Y
END AND2X1
MACRO DFFX1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 2.400 BY 2.000 ;
  SYMMETRY X Y ;
  SITE CoreSite ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.2 0.8 0.3 1.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.6 0.8 0.7 1.2 ; END END D
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 2.0 0.8 2.1 1.2 ; END END Q
END DFFX1
END LIBRARY
)LEF");

        writeText(inc_lib, R"LIB(library(ieco_01_05_lib) {
  delay_model : table_lookup ;
  time_unit : "1ps" ;
  voltage_unit : "1V" ;
  current_unit : "1mA" ;
  pulling_resistance_unit : "1kohm" ;
  capacitive_load_unit (1, pf) ;
  slew_lower_threshold_pct_rise : 20.0 ;
  slew_upper_threshold_pct_rise : 80.0 ;
  slew_lower_threshold_pct_fall : 20.0 ;
  slew_upper_threshold_pct_fall : 80.0 ;
  input_threshold_pct_rise : 50.0 ;
  input_threshold_pct_fall : 50.0 ;
  output_threshold_pct_rise : 50.0 ;
  output_threshold_pct_fall : 50.0 ;
  lu_table_template(t2x2) {
    variable_1 : input_net_transition ;
    variable_2 : total_output_net_capacitance ;
    index_1 ("10.0, 200.0") ;
    index_2 ("0.002, 0.100") ;
  }
  lu_table_template(c2x2) {
    variable_1 : constrained_pin_transition ;
    variable_2 : related_pin_transition ;
    index_1 ("10.0, 200.0") ;
    index_2 ("10.0, 200.0") ;
  }
  cell(BUFX1) {
    area : 1.0 ;
    pin(A) { direction : input ; capacitance : 0.005 ; max_transition : 120.0 ; }
    pin(Y) {
      direction : output ;
      function : "A" ;
      max_capacitance : 0.060 ;
      max_transition : 120.0 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("60.0, 180.0", "85.0, 220.0") ; }
        cell_fall(t2x2) { values("58.0, 176.0", "83.0, 216.0") ; }
        rise_transition(t2x2) { values("25.0, 110.0", "45.0, 150.0") ; }
        fall_transition(t2x2) { values("24.0, 108.0", "43.0, 146.0") ; }
      }
    }
  }
  cell(BUFX2) {
    area : 2.0 ;
    pin(A) { direction : input ; capacitance : 0.025 ; max_transition : 120.0 ; }
    pin(Y) {
      direction : output ;
      function : "A" ;
      max_capacitance : 0.250 ;
      max_transition : 120.0 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("20.0, 60.0", "32.0, 80.0") ; }
        cell_fall(t2x2) { values("19.0, 58.0", "31.0, 78.0") ; }
        rise_transition(t2x2) { values("12.0, 48.0", "20.0, 68.0") ; }
        fall_transition(t2x2) { values("11.0, 46.0", "19.0, 66.0") ; }
      }
    }
  }
  cell(AND2X1) {
    area : 1.5 ;
    pin(A) { direction : input ; capacitance : 0.005 ; max_transition : 120.0 ; }
    pin(B) { direction : input ; capacitance : 0.005 ; max_transition : 120.0 ; }
    pin(Y) {
      direction : output ;
      function : "(A & B)" ;
      max_capacitance : 0.150 ;
      max_transition : 120.0 ;
      timing() {
        related_pin : "A" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("35.0, 100.0", "50.0, 130.0") ; }
        cell_fall(t2x2) { values("33.0, 96.0", "48.0, 126.0") ; }
        rise_transition(t2x2) { values("18.0, 75.0", "30.0, 100.0") ; }
        fall_transition(t2x2) { values("17.0, 72.0", "29.0, 96.0") ; }
      }
      timing() {
        related_pin : "B" ;
        timing_sense : positive_unate ;
        cell_rise(t2x2) { values("36.0, 102.0", "52.0, 132.0") ; }
        cell_fall(t2x2) { values("34.0, 98.0", "50.0, 128.0") ; }
        rise_transition(t2x2) { values("18.0, 75.0", "30.0, 100.0") ; }
        fall_transition(t2x2) { values("17.0, 72.0", "29.0, 96.0") ; }
      }
    }
  }
  cell(DFFX1) {
    area : 4.0 ;
    ff(IQ, IQN) { clocked_on : "CK" ; next_state : "D" ; }
    pin(CK) { direction : input ; clock : true ; capacitance : 0.006 ; }
    pin(D) {
      direction : input ;
      capacitance : 0.004 ;
      max_transition : 120.0 ;
      timing() {
        related_pin : "CK" ;
        timing_type : setup_rising ;
        rise_constraint(c2x2) { values("25.0, 30.0", "30.0, 35.0") ; }
        fall_constraint(c2x2) { values("25.0, 30.0", "30.0, 35.0") ; }
      }
      timing() {
        related_pin : "CK" ;
        timing_type : hold_rising ;
        rise_constraint(c2x2) { values("15.0, 18.0", "18.0, 22.0") ; }
        fall_constraint(c2x2) { values("15.0, 18.0", "18.0, 22.0") ; }
      }
    }
    pin(Q) {
      direction : output ;
      function : "IQ" ;
      max_capacitance : 0.250 ;
      timing() {
        related_pin : "CK" ;
        timing_type : rising_edge ;
        cell_rise(t2x2) { values("45.0, 95.0", "60.0, 120.0") ; }
        cell_fall(t2x2) { values("43.0, 92.0", "58.0, 116.0") ; }
        rise_transition(t2x2) { values("16.0, 55.0", "24.0, 75.0") ; }
        fall_transition(t2x2) { values("15.0, 52.0", "23.0, 72.0") ; }
      }
    }
  }
}
)LIB");

        // --- Test 13 (IECO-01): Generated clock incremental insertion delay & UAF safety ---
        {
          const fs::path gdef = work_dir / "ieco01_genclk.def";
          const fs::path gsdc = work_dir / "ieco01_genclk.sdc";
          writeText(gdef, R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN ieco01_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 20000 ) ;
ROW r0 CoreSite 0 0 N DO 160 BY 1 STEP 200 0 ;
ROW r1 CoreSite 0 2000 N DO 160 BY 1 STEP 200 0 ;
COMPONENTS 8 ;
  - u_cb1 BUFX1 + PLACED ( 2000 0 ) N ;
  - u_cb2 BUFX1 + PLACED ( 4000 0 ) N ;
  - u_div DFFX1 + PLACED ( 6000 0 ) N ;
  - u_ff_main DFFX1 + PLACED ( 8000 2000 ) N ;
  - u_d1 BUFX1 + PLACED ( 12000 2000 ) N ;
  - u_ff_g1 DFFX1 + PLACED ( 16000 2000 ) N ;
  - u_d2 BUFX1 + PLACED ( 20000 2000 ) N ;
  - u_ff_g2 DFFX1 + PLACED ( 24000 2000 ) N ;
END COMPONENTS
PINS 4 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - din_m + NET din_m + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - din_g + NET din_g + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 4000 ) N ;
  - dout_g + NET dout_g + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 30000 2000 ) N ;
END PINS
NETS 11 ;
  - clk ( PIN clk ) ( u_cb1 A ) + USE CLOCK ;
  - n_cb1 ( u_cb1 Y ) ( u_cb2 A ) ( u_ff_main CK ) + USE CLOCK ;
  - n_cb2 ( u_cb2 Y ) ( u_div CK ) + USE CLOCK ;
  - n_gclk ( u_div Q ) ( u_ff_g1 CK ) ( u_ff_g2 CK ) + USE CLOCK ;
  - din_m ( PIN din_m ) ( u_ff_main D ) + USE SIGNAL ;
  - din_g ( PIN din_g ) ( u_div D ) + USE SIGNAL ;
  - n_m_q ( u_ff_main Q ) ( u_d1 A ) + USE SIGNAL ;
  - n_d1 ( u_d1 Y ) ( u_ff_g1 D ) + USE SIGNAL ;
  - n_g1_q ( u_ff_g1 Q ) ( u_d2 A ) + USE SIGNAL ;
  - n_d2 ( u_d2 Y ) ( u_ff_g2 D ) + USE SIGNAL ;
  - dout_g ( u_ff_g2 Q ) ( PIN dout_g ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");
          writeText(gsdc, R"SDC(
create_clock -name clk -period 400.0 [get_ports clk]
create_generated_clock -name gclk -source [get_ports clk] -divide_by 2 [get_pins u_div/Q]
set_propagated_clock [all_clocks]
set_timing_derate -early 0.90
set_timing_derate -late 1.10
set_input_transition 15.0 [get_ports {clk din_m din_g}]
set_input_delay -clock clk 20.0 [get_ports din_m]
set_input_delay -clock gclk 20.0 [get_ports din_g]
set_output_delay -clock gclk 30.0 [get_ports dout_g]
)SDC");

          idb::IdbBuilder b;
          std::vector<std::string> lefs{inc_lef.string()};
          b.buildLef(lefs);
          b.buildDef(gdef.string());
          ieco::EcoSession sess;
          auto& dv = sess.design();
          auto& tv = sess.timing();
          check(dv.attach(b.get_def_service()->get_design(), b.get_def_service()->get_layout()),
                "IECO-01 attach design failed");
          ieco::OpenStaAttachConfig cfg;
          cfg.max_lib_paths = {inc_lib.string()};
          cfg.sdc_path = gsdc.string();
          cfg.propagate_all_clocks = true;
          cfg.crpr_enabled = true;
          check(tv.attachFromOpenSta(cfg), "IECO-01 attachFromOpenSta failed");
          tv.updateIncremental();

          const ieco::InstId cb1 = dv.findInst("u_cb1");
          const ieco::InstId cb2 = dv.findInst("u_cb2");
          const ieco::InstId ffg1 = dv.findInst("u_ff_g1");
          const ieco::InstId ffg2 = dv.findInst("u_ff_g2");
          const ieco::MasterId mb1 = dv.findMaster("BUFX1");
          const ieco::MasterId mb2 = dv.findMaster("BUFX2");
          const ieco::PinId ffg1_ck = dv.findInstPin(ffg1, "CK");
          const ieco::PinId ffg1_d = dv.findInstPin(ffg1, "D");
          const ieco::PinId ffg2_d = dv.findInstPin(ffg2, "D");
          const ieco::PinId cb2_a = dv.findInstPin(cb2, "A");
          const ieco::PinId div_ck = dv.findInstPin(dv.findInst("u_div"), "CK");
          const ieco::PinId cb2_y = dv.findInstPin(cb2, "Y");
          const ieco::NetId n_cb1 = dv.findNet("n_cb1");
          const ieco::NetId n_cb2 = dv.findNet("n_cb2");
          ieco::PinId dout_g = ieco::kInvalidId;
          for (ieco::PinId pid : dv.netPins(dv.findNet("dout_g"))) {
            if (dv.pinIsIoPort(pid)) dout_g = pid;
          }
          check(dout_g != ieco::kInvalidId, "IECO-01 missing dout_g port");

          auto checkGenClkParity = [&](const std::string& stage) -> float {
            tv.updateIncremental();
            const auto inc_m = tv.globalMetrics();
            const float inc_ck = tv.pinArrival(ffg1_ck, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const float inc_s1 = tv.pinWorstSlack(ffg1_d, ieco::CornerMode::kLate);
            const float inc_h1 = tv.pinWorstSlack(ffg1_d, ieco::CornerMode::kEarly);
            const float inc_s2 = tv.pinWorstSlack(ffg2_d, ieco::CornerMode::kLate);
            const float inc_po = tv.pinWorstSlack(dout_g, ieco::CornerMode::kLate);
            const float inc_po_h = tv.pinWorstSlack(dout_g, ieco::CornerMode::kEarly);
            tv.syncFromAuthoritativeSta();
            const auto auth_m = tv.globalMetrics();
            const float auth_ck = tv.pinArrival(ffg1_ck, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const float auth_s1 = tv.pinWorstSlack(ffg1_d, ieco::CornerMode::kLate);
            const float auth_h1 = tv.pinWorstSlack(ffg1_d, ieco::CornerMode::kEarly);
            const float auth_s2 = tv.pinWorstSlack(ffg2_d, ieco::CornerMode::kLate);
            const float auth_po = tv.pinWorstSlack(dout_g, ieco::CornerMode::kLate);
            const float auth_po_h = tv.pinWorstSlack(dout_g, ieco::CornerMode::kEarly);
            check(std::abs(inc_ck - auth_ck) < 1e-13f &&
                      std::abs(inc_s1 - auth_s1) < 1e-13f &&
                      std::abs(inc_h1 - auth_h1) < 1e-13f &&
                      std::abs(inc_s2 - auth_s2) < 1e-13f &&
                      std::abs(inc_po - auth_po) < 1e-13f &&
                      std::abs(inc_po_h - auth_po_h) < 1e-13f &&
                      std::abs(inc_m.setup_wns - auth_m.setup_wns) < 1e-13f &&
                      std::abs(inc_m.setup_tns - auth_m.setup_tns) < 1e-13f &&
                      std::abs(inc_m.hold_wns - auth_m.hold_wns) < 1e-13f &&
                      std::abs(inc_m.hold_tns - auth_m.hold_tns) < 1e-13f,
                  "IECO-01 parity mismatch at " + stage + " ck=" + std::to_string(inc_ck * 1e12f) +
                      "/" + std::to_string(auth_ck * 1e12f) + " s1=" + std::to_string(inc_s1 * 1e12f) +
                      "/" + std::to_string(auth_s1 * 1e12f) + " po=" + std::to_string(inc_po * 1e12f) +
                      "/" + std::to_string(auth_po * 1e12f));
            return inc_ck;
          };

          const float ck_base = checkGenClkParity("baseline");
          // 13a. Resize shared source-path buffer u_cb1 (BUFX1 -> BUFX2)
          check(dv.replaceMaster(cb1, mb2), "IECO-01 resize u_cb1 failed");
          const float ck_after_sz = checkGenClkParity("resize u_cb1");
          check(ck_after_sz < ck_base - 15e-12f,
                "IECO-01 resizing u_cb1 must reduce generated clock arrival incrementally");

          // 13b. Insert buffer on genclk source path (n_cb1 -> u_cb2/A)
          const ieco::PinId ins_loads[1] = {cb2_a};
          const auto ins = dv.insertBuffer(n_cb1, ins_loads, mb1);
          check(ins.ok(), "IECO-01 insertBuffer on source path failed");
          const float ck_after_ins = checkGenClkParity("insert source buffer");
          check(ck_after_ins > ck_after_sz + 30e-12f,
                "IECO-01 inserting source buffer must increase generated clock arrival");

          // 13c. Add RC parasitics on genclk source net n_cb2
          ieco::NetRcTree cb2_rc;
          cb2_rc.net = n_cb2;
          cb2_rc.node_pins = {cb2_y, div_ck};
          cb2_rc.node_cap_f = {15e-15, 15e-15};
          cb2_rc.segments = {{0, 1, 800.0, 20e-15}};
          tv.setNetRcTree(cb2_rc);
          const float ck_after_rc = checkGenClkParity("source net RC");
          check(ck_after_rc > ck_after_ins + 15e-12f,
                "IECO-01 source-net RC must shift generated clock arrival incrementally");

          // 13d. Remove buffer from genclk source path (UAF stress on Genclks vertex/path maps!)
          check(dv.removeBuffer(ins.buffer), "IECO-01 removeBuffer on source path failed");
          const float ck_after_rem = checkGenClkParity("remove source buffer");
          check(ck_after_rem < ck_after_rc - 30e-12f,
                "IECO-01 removing source buffer must reduce generated clock arrival with zero UAF");

          // 13e. TrialScope kFullIncremental resize on source path + rollback
          const auto pre_trial_m = tv.globalMetrics();
          const float pre_trial_ck = tv.pinArrival(ffg1_ck, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          {
            ieco::EcoTransaction tx(dv);
            ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&cb2, 1));
            check(dv.replaceMaster(cb2, mb2), "IECO-01 trial resize cb2 failed");
            const auto tr = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
            check(tr.valid, "IECO-01 trial must be valid");
            const float trial_ck = tv.pinArrival(ffg1_ck, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            check(trial_ck < pre_trial_ck - 20e-12f,
                  "IECO-01 trial resize on genclk source path must shift gclk arrival");
            tx.rollback();
          }
          const float post_rb_ck = checkGenClkParity("post TrialScope rollback");
          const auto post_rb_m = tv.globalMetrics();
          check(std::abs(post_rb_ck - pre_trial_ck) < 1e-13f &&
                    std::abs(post_rb_m.setup_wns - pre_trial_m.setup_wns) < 1e-13f,
                "IECO-01 TrialScope rollback must restore exact generated clock timing");
          std::cout << "[IECO-01] genclk inc parity PASSED (base=" << ck_base * 1e12f
                    << "ps -> sz=" << ck_after_sz * 1e12f << "ps -> ins=" << ck_after_ins * 1e12f
                    << "ps -> rc=" << ck_after_rc * 1e12f << "ps -> rem=" << ck_after_rem * 1e12f
                    << "ps)\n";
          sess.flushAllAndDetach();
        }

        // --- Test 14 (IECO-02): set_output_delay -reference_pin & genclk target clock parity ---
        {
          const fs::path odef = work_dir / "ieco02_outdelay.def";
          const fs::path osdc = work_dir / "ieco02_outdelay.sdc";
          writeText(odef, R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN ieco02_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 20000 ) ;
ROW r0 CoreSite 0 0 N DO 160 BY 1 STEP 200 0 ;
COMPONENTS 7 ;
  - u_clk_launch BUFX1 + PLACED ( 2000 0 ) N ;
  - u_clk_ref BUFX1 + PLACED ( 4000 0 ) N ;
  - u_clk_gbuf BUFX1 + PLACED ( 6000 0 ) N ;
  - u_ff_ref DFFX1 + PLACED ( 8000 0 ) N ;
  - u_ff_gclk DFFX1 + PLACED ( 12000 0 ) N ;
  - u_ref_load BUFX1 + PLACED ( 16000 0 ) N ;
  - u_gbuf_load BUFX1 + PLACED ( 18000 0 ) N ;
END COMPONENTS
PINS 4 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - dout_ref + NET dout_ref + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 20000 0 ) N ;
  - dout_gclk + NET dout_gclk + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 20000 2000 ) N ;
END PINS
NETS 9 ;
  - clk ( PIN clk ) ( u_clk_launch A ) ( u_clk_ref A ) ( u_clk_gbuf A ) + USE CLOCK ;
  - n_launch_ck ( u_clk_launch Y ) ( u_ff_ref CK ) ( u_ff_gclk CK ) + USE CLOCK ;
  - n_ref_ck ( u_clk_ref Y ) ( u_ref_load A ) + USE CLOCK ;
  - n_ref_sink ( u_ref_load Y ) + USE SIGNAL ;
  - n_gbuf_ck ( u_clk_gbuf Y ) ( u_gbuf_load A ) + USE CLOCK ;
  - n_gbuf_sink ( u_gbuf_load Y ) + USE SIGNAL ;
  - din ( PIN din ) ( u_ff_ref D ) ( u_ff_gclk D ) + USE SIGNAL ;
  - dout_ref ( u_ff_ref Q ) ( PIN dout_ref ) + USE SIGNAL ;
  - dout_gclk ( u_ff_gclk Q ) ( PIN dout_gclk ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");
          writeText(osdc, R"SDC(
create_clock -name clk -period 200.0 [get_ports clk]
create_generated_clock -name gclk_ref -source [get_ports clk] -divide_by 1 -combinational [get_pins u_clk_gbuf/Y]
set_propagated_clock [all_clocks]
set_timing_derate -early 0.90
set_timing_derate -late 1.10
set_input_transition 15.0 [get_ports {clk din}]
set_input_delay -clock clk 10.0 [get_ports din]
set_output_delay -clock clk -reference_pin [get_pins u_clk_ref/Y] 120.0 [get_ports dout_ref]
set_output_delay -clock gclk_ref 120.0 [get_ports dout_gclk]
)SDC");

          idb::IdbBuilder b;
          std::vector<std::string> lefs{inc_lef.string()};
          b.buildLef(lefs);
          b.buildDef(odef.string());
          ieco::EcoSession sess;
          auto& dv = sess.design();
          auto& tv = sess.timing();
          check(dv.attach(b.get_def_service()->get_design(), b.get_def_service()->get_layout()),
                "IECO-02 attach design failed");
          ieco::OpenStaAttachConfig cfg;
          cfg.max_lib_paths = {inc_lib.string()};
          cfg.sdc_path = osdc.string();
          cfg.propagate_all_clocks = true;
          cfg.crpr_enabled = true;
          check(tv.attachFromOpenSta(cfg), "IECO-02 attachFromOpenSta failed");
          tv.updateIncremental();

          const ieco::InstId clk_ref = dv.findInst("u_clk_ref");
          const ieco::InstId clk_gbuf = dv.findInst("u_clk_gbuf");
          const ieco::MasterId mb2 = dv.findMaster("BUFX2");
          const ieco::NetId n_ref_ck = dv.findNet("n_ref_ck");
          const ieco::PinId ref_y = dv.findInstPin(clk_ref, "Y");
          const ieco::PinId load_a = dv.findInstPin(dv.findInst("u_ref_load"), "A");
          ieco::PinId po_ref = ieco::kInvalidId, po_gclk = ieco::kInvalidId;
          for (ieco::PinId p : dv.netPins(dv.findNet("dout_ref"))) {
            if (dv.pinIsIoPort(p)) po_ref = p;
          }
          for (ieco::PinId p : dv.netPins(dv.findNet("dout_gclk"))) {
            if (dv.pinIsIoPort(p)) po_gclk = p;
          }
          check(po_ref != ieco::kInvalidId && po_gclk != ieco::kInvalidId, "IECO-02 missing PO pins");

          const float base_ref_slk = tv.pinWorstSlack(po_ref, ieco::CornerMode::kLate);
          const float base_gclk_slk = tv.pinWorstSlack(po_gclk, ieco::CornerMode::kLate);
          const auto base_io = tv.groupMetrics().io;

          // Mutate ONLY u_clk_ref (driver pin -reference_pin) and u_clk_gbuf (gclk_ref source) —
          // data path untouched!
          check(dv.replaceMaster(clk_ref, mb2) && dv.replaceMaster(clk_gbuf, mb2),
                "IECO-02 resize u_clk_ref/u_clk_gbuf failed");
          tv.updateIncremental();
          const float inc_ref_slk = tv.pinWorstSlack(po_ref, ieco::CornerMode::kLate);
          const float inc_gclk_slk = tv.pinWorstSlack(po_gclk, ieco::CornerMode::kLate);
          const auto inc_m = tv.globalMetrics();
          const auto inc_io = tv.groupMetrics().io;
          tv.syncFromAuthoritativeSta();
          const float auth_ref_slk = tv.pinWorstSlack(po_ref, ieco::CornerMode::kLate);
          const float auth_gclk_slk = tv.pinWorstSlack(po_gclk, ieco::CornerMode::kLate);
          const auto auth_m = tv.globalMetrics();
          const auto auth_io = tv.groupMetrics().io;

          check(std::abs(inc_ref_slk - base_ref_slk) > 20e-12f &&
                    std::abs(inc_gclk_slk - base_gclk_slk) > 20e-12f &&
                    std::abs(inc_io.raw_setup_wns - base_io.raw_setup_wns) > 20e-12f,
                "IECO-02 reference_pin / gclk resize must shift output_delay slacks incrementally "
                "(ref " + std::to_string(base_ref_slk * 1e12f) + "->" +
                    std::to_string(inc_ref_slk * 1e12f) + "/" +
                    std::to_string(auth_ref_slk * 1e12f) + " gclk " +
                    std::to_string(base_gclk_slk * 1e12f) + "->" +
                    std::to_string(inc_gclk_slk * 1e12f) + "/" +
                    std::to_string(auth_gclk_slk * 1e12f) + ")");
          check(std::abs(inc_ref_slk - auth_ref_slk) < 1e-13f &&
                    std::abs(inc_gclk_slk - auth_gclk_slk) < 1e-13f &&
                    std::abs(inc_m.setup_wns - auth_m.setup_wns) < 1e-13f &&
                    std::abs(inc_m.setup_tns - auth_m.setup_tns) < 1e-13f &&
                    std::abs(inc_io.raw_setup_wns - auth_io.raw_setup_wns) < 1e-13f &&
                    std::abs(inc_io.setup_tns - auth_io.setup_tns) < 1e-13f,
                "IECO-02 incremental output_delay slacks & ep_cache must match full STA bit-exact");

          // Also mutate RC on n_ref_ck (shifts u_clk_ref/Y arrival via load cap)
          ieco::NetRcTree ref_rc;
          ref_rc.net = n_ref_ck;
          ref_rc.node_pins = {ref_y, load_a};
          ref_rc.node_cap_f = {30e-15, 30e-15};
          ref_rc.segments = {{0, 1, 500.0, 20e-15}};
          tv.setNetRcTree(ref_rc);
          tv.updateIncremental();
          const float inc_rc_ref = tv.pinWorstSlack(po_ref, ieco::CornerMode::kLate);
          const float inc_rc_gclk = tv.pinWorstSlack(po_gclk, ieco::CornerMode::kLate);
          const auto inc_rc_m = tv.globalMetrics();
          tv.syncFromAuthoritativeSta();
          check(std::abs(inc_rc_ref - inc_ref_slk) > 10e-12f &&
                    std::abs(inc_rc_ref - tv.pinWorstSlack(po_ref, ieco::CornerMode::kLate)) < 1e-13f &&
                    std::abs(inc_rc_gclk - tv.pinWorstSlack(po_gclk, ieco::CornerMode::kLate)) < 1e-13f &&
                    std::abs(inc_rc_m.setup_wns - tv.globalMetrics().setup_wns) < 1e-13f,
                "IECO-02 RC change on reference_pin net must match full STA bit-exact");
          std::cout << "[IECO-02] output_delay ref_pin & gclk inc parity PASSED (ref_slk "
                    << base_ref_slk * 1e12f << " -> " << inc_ref_slk * 1e12f << " -> "
                    << inc_rc_ref * 1e12f << " ps)\n";
          sess.flushAllAndDetach();
        }

        // --- Test 15 (IECO-03): Propagated clock-tree edits, AND2 clock-gate & disconnectPinBefore ---
        {
          const fs::path cdef = work_dir / "ieco03_clk_tree.def";
          const fs::path csdc = work_dir / "ieco03_clk_tree.sdc";
          // Intentionally mark clk_sdc as + USE SIGNAL (SDC-only clock net, no DEF USE CLOCK!)
          writeText(cdef, R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN ieco03_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 20000 ) ;
ROW r0 CoreSite 0 0 N DO 160 BY 1 STEP 200 0 ;
COMPONENTS 6 ;
  - u_ff1 DFFX1 + PLACED ( 2000 0 ) N ;
  - u_ff2 DFFX1 + PLACED ( 8000 0 ) N ;
  - u_ff_en DFFX1 + PLACED ( 2000 2000 ) N ;
  - u_en_buf BUFX1 + PLACED ( 6000 2000 ) N ;
  - u_leaf_drv BUFX1 + PLACED ( 12000 0 ) N ;
  - u_leaf_sink BUFX1 + PLACED ( 16000 0 ) N ;
END COMPONENTS
PINS 4 ;
  - clk_sdc + NET clk_sdc + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 24000 0 ) N ;
  - dout_leaf + NET dout_leaf + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 24000 2000 ) N ;
END PINS
NETS 9 ;
  - clk_sdc ( PIN clk_sdc ) ( u_ff1 CK ) ( u_ff2 CK ) ( u_ff_en CK ) + USE SIGNAL ;
  - din ( PIN din ) ( u_ff1 D ) ( u_ff_en D ) + USE SIGNAL ;
  - n_q1 ( u_ff1 Q ) ( u_ff2 D ) ( u_leaf_drv A ) + USE SIGNAL ;
  - n_en_q ( u_ff_en Q ) ( u_en_buf A ) + USE SIGNAL ;
  - n_en ( u_en_buf Y ) + USE SIGNAL ;
  - dout ( u_ff2 Q ) ( PIN dout ) + USE SIGNAL ;
  - n_leaf ( u_leaf_drv Y ) ( u_leaf_sink A ) + USE SIGNAL ;
  - dout_leaf ( u_leaf_sink Y ) ( PIN dout_leaf ) + USE SIGNAL ;
  - n_unused + USE SIGNAL ;
END NETS
END DESIGN
)DEF");
          writeText(csdc, R"SDC(
create_clock -name clk -period 400.0 [get_ports clk_sdc]
set_propagated_clock [all_clocks]
set_input_transition 15.0 [get_ports {clk_sdc din}]
set_input_delay -clock clk 20.0 [get_ports din]
set_output_delay -clock clk 30.0 [get_ports {dout dout_leaf}]
)SDC");

          idb::IdbBuilder b;
          std::vector<std::string> lefs{inc_lef.string()};
          b.buildLef(lefs);
          b.buildDef(cdef.string());
          ieco::EcoSession sess;
          auto& dv = sess.design();
          auto& tv = sess.timing();
          check(dv.attach(b.get_def_service()->get_design(), b.get_def_service()->get_layout()),
                "IECO-03 attach design failed");
          ieco::OpenStaAttachConfig cfg;
          cfg.max_lib_paths = {inc_lib.string()};
          cfg.sdc_path = csdc.string();
          cfg.propagate_all_clocks = true;
          check(tv.attachFromOpenSta(cfg), "IECO-03 attachFromOpenSta failed");
          tv.updateIncremental();

          const ieco::NetId clk_net = dv.findNet("clk_sdc");
          const ieco::InstId ff1 = dv.findInst("u_ff1");
          const ieco::InstId ff2 = dv.findInst("u_ff2");
          const ieco::PinId ff1_ck = dv.findInstPin(ff1, "CK");
          const ieco::PinId ff2_ck = dv.findInstPin(ff2, "CK");
          const ieco::MasterId mb1 = dv.findMaster("BUFX1");
          const ieco::MasterId mand2 = dv.findMaster("AND2X1");
          check(tv.isClockNet(clk_net), "IECO-03 SDC-only clock net must be recognized at attach");

          // 15a. Insert clock buffer on SDC-only clock net -> split net must become a clock net
          //      and NOT pollute data DRV sets even under heavy cap!
          const ieco::PinId ck_loads[1] = {ff1_ck};
          const auto ck_ins = dv.insertBuffer(clk_net, ck_loads, mb1);
          check(ck_ins.ok(), "IECO-03 insertBuffer on SDC-only clock net failed");
          ieco::NetRcTree heavy_ck_rc;
          heavy_ck_rc.net = ck_ins.output_net;
          heavy_ck_rc.node_pins = {ck_ins.output_pin, ff1_ck};
          heavy_ck_rc.node_cap_f = {120e-15, 120e-15};
          heavy_ck_rc.segments = {{0, 1, 200.0, 10e-15}};
          tv.setNetRcTree(heavy_ck_rc);
          tv.updateIncremental();
          check(tv.isClockNet(ck_ins.output_net),
                "IECO-03 newly split SDC-only clock net must have isClockNet() == true");
          const auto m_split = tv.globalMetrics();
          check(m_split.cap_violations == 0 && m_split.slew_violations == 0,
                "IECO-03 split SDC-only clock net must not pollute data DRV violation counts");
          tv.syncFromAuthoritativeSta();
          const auto m_split_auth = tv.globalMetrics();
          check(std::abs(m_split.setup_wns - m_split_auth.setup_wns) < 1e-13f &&
                    std::abs(m_split.hold_wns - m_split_auth.hold_wns) < 1e-13f,
                "IECO-03 split SDC-only clock net timing must match full STA");

          // 15b. Insert combinational clock gate AND2 driving ff2/CK -> enable pin B becomes endpoint!
          const ieco::InstId cg = dv.createInst("u_comb_cg", mand2, {10000, 2000});
          const ieco::NetId cg_out = dv.createNet("n_cg_clk");
          const ieco::PinId cg_a = dv.findInstPin(cg, "A");
          const ieco::PinId cg_b = dv.findInstPin(cg, "B");
          const ieco::PinId cg_y = dv.findInstPin(cg, "Y");
          check(dv.disconnectPin(ff2_ck) && dv.connectPin(cg_a, clk_net) &&
                    dv.connectPin(cg_b, dv.findNet("n_en")) && dv.connectPin(cg_y, cg_out) &&
                    dv.connectPin(ff2_ck, cg_out),
                "IECO-03 connect combinational clock gate failed");
          tv.updateIncremental();
          const bool inc_cg_ep = tv.isEndpointPin(cg_b);
          const auto inc_cg_m = tv.globalMetrics();
          const auto inc_cg_grp = tv.groupMetrics();
          const float inc_cg_slk = tv.pinWorstSlack(cg_b, ieco::CornerMode::kLate);
          check(tv.isClockNet(cg_out), "IECO-03 gated clock output net must be a clock net");
          check(inc_cg_ep && inc_cg_grp.reg2icg.measured_setup_endpoints >= 1 &&
                    std::isfinite(inc_cg_slk),
                "IECO-03 combinational clock-gate enable pin must incrementally become an endpoint");
          tv.syncFromAuthoritativeSta();
          const auto auth_cg_m = tv.globalMetrics();
          const auto auth_cg_grp = tv.groupMetrics();
          const float auth_cg_slk = tv.pinWorstSlack(cg_b, ieco::CornerMode::kLate);
          check(std::abs(inc_cg_slk - auth_cg_slk) < 1e-13f &&
                    std::abs(inc_cg_m.setup_wns - auth_cg_m.setup_wns) < 1e-13f &&
                    std::abs(inc_cg_m.setup_tns - auth_cg_m.setup_tns) < 1e-13f &&
                    inc_cg_grp.reg2icg.measured_setup_endpoints ==
                        auth_cg_grp.reg2icg.measured_setup_endpoints,
                "IECO-03 combinational clock-gate insert must match full STA bit-exact");

          // 15c. Step 1: Disconnect ff2/CK from cg_out & reconnect directly to clk_net -> stale
          //      hasDownstreamClkPin on u_comb_cg must clear so gated-clock check disappears
          //      (reg2icg drops to 0 and cg_b slack becomes unconstrained +inf), matching full STA!
          check(dv.disconnectPin(ff2_ck) && dv.connectPin(ff2_ck, clk_net),
                "IECO-03 disconnect combinational clock gate from FF failed");
          tv.updateIncremental();
          const auto inc_after_grp = tv.groupMetrics();
          const auto inc_after_m = tv.globalMetrics();
          const float inc_cg_slk_after = tv.pinWorstSlack(cg_b, ieco::CornerMode::kLate);
          const bool inc_cg_ep_mid = tv.isEndpointPin(cg_b);
          tv.syncFromAuthoritativeSta();
          const auto auth_after_grp = tv.groupMetrics();
          const auto auth_after_m = tv.globalMetrics();
          const float auth_cg_slk_after = tv.pinWorstSlack(cg_b, ieco::CornerMode::kLate);
          const bool auth_cg_ep_mid = tv.isEndpointPin(cg_b);
          check(inc_cg_ep_mid == auth_cg_ep_mid &&
                    !std::isfinite(inc_cg_slk_after) && !std::isfinite(auth_cg_slk_after) &&
                    inc_after_grp.reg2icg.measured_setup_endpoints == 0 &&
                    auth_after_grp.reg2icg.measured_setup_endpoints == 0 &&
                    std::abs(inc_after_m.setup_wns - auth_after_m.setup_wns) < 1e-13f &&
                    std::abs(inc_after_m.setup_tns - auth_after_m.setup_tns) < 1e-13f,
                "IECO-03 disconnecting clock gate from FF must clear hasDownstreamClkPin & check");

          // 15c. Step 2: Disconnect cg_a from clk_net -> ClkNetwork & endpoint_flags_ must clear!
          check(dv.disconnectPin(cg_a), "IECO-03 disconnect cg_a from clk_net failed");
          tv.updateIncremental();
          const bool inc_cg_ep_off = tv.isEndpointPin(cg_b);
          const bool inc_cg_out_clk = tv.isClockNet(cg_out);
          tv.syncFromAuthoritativeSta();
          const bool auth_cg_ep_off = tv.isEndpointPin(cg_b);
          const bool auth_cg_out_clk = tv.isClockNet(cg_out);
          check(!inc_cg_ep_off && !auth_cg_ep_off && !inc_cg_out_clk && !auth_cg_out_clk,
                "IECO-03 disconnecting clock input of AND2 must clear ClkNetwork & endpoint_flags");

          // 15d. disconnectPinBefore fanout-removal endpoint parity on u_leaf_drv/Y
          const ieco::PinId leaf_sink_a = dv.findInstPin(dv.findInst("u_leaf_sink"), "A");
          check(dv.disconnectPin(leaf_sink_a), "IECO-03 disconnect leaf_sink_a failed");
          tv.updateIncremental();
          auto inc_eps = tv.allEndpointPins();
          std::sort(inc_eps.begin(), inc_eps.end());
          const auto inc_disc_m = tv.globalMetrics();
          tv.syncFromAuthoritativeSta();
          auto auth_eps = tv.allEndpointPins();
          std::sort(auth_eps.begin(), auth_eps.end());
          const auto auth_disc_m = tv.globalMetrics();
          check(inc_eps == auth_eps &&
                    std::abs(inc_disc_m.setup_wns - auth_disc_m.setup_wns) < 1e-13f,
                "IECO-03 disconnectPinBefore must keep endpoint set identical to full STA");
          std::cout << "[IECO-03] clock-tree split, AND2 clock-gate & disconnectPin parity PASSED\n";
          sess.flushAllAndDetach();
        }

        // --- Test 16 (IECO-04): TrialScope rollback vs commit classification (move-only & RC-only) ---
        {
          const fs::path tdef = work_dir / "ieco04_trial.def";
          const fs::path tsdc = work_dir / "ieco04_trial.sdc";
          writeText(tdef, R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN ieco04_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 20000 ) ;
ROW r0 CoreSite 0 0 N DO 160 BY 1 STEP 200 0 ;
COMPONENTS 4 ;
  - u_ff1 DFFX1 + PLACED ( 2000 0 ) N ;
  - u_b1 BUFX1 + PLACED ( 6000 0 ) N ;
  - u_b2 BUFX1 + PLACED ( 10000 0 ) N ;
  - u_ff2 DFFX1 + PLACED ( 14000 0 ) N ;
END COMPONENTS
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 20000 0 ) N ;
END PINS
NETS 6 ;
  - clk ( PIN clk ) ( u_ff1 CK ) ( u_ff2 CK ) + USE CLOCK ;
  - din ( PIN din ) ( u_ff1 D ) + USE SIGNAL ;
  - n1 ( u_ff1 Q ) ( u_b1 A ) + USE SIGNAL ;
  - n2 ( u_b1 Y ) ( u_b2 A ) + USE SIGNAL ;
  - n3 ( u_b2 Y ) ( u_ff2 D ) + USE SIGNAL ;
  - dout ( u_ff2 Q ) ( PIN dout ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");
          writeText(tsdc, R"SDC(
create_clock -name clk -period 500.0 [get_ports clk]
set_input_transition 15.0 [get_ports {clk din}]
set_input_delay -clock clk 10.0 [get_ports din]
set_output_delay -clock clk 10.0 [get_ports dout]
)SDC");

          idb::IdbBuilder b;
          std::vector<std::string> lefs{inc_lef.string()};
          b.buildLef(lefs);
          b.buildDef(tdef.string());
          ieco::EcoSession sess;
          auto& dv = sess.design();
          auto& tv = sess.timing();
          check(dv.attach(b.get_def_service()->get_design(), b.get_def_service()->get_layout()),
                "IECO-04 attach design failed");
          ieco::OpenStaAttachConfig cfg;
          cfg.max_lib_paths = {inc_lib.string()};
          cfg.sdc_path = tsdc.string();
          check(tv.attachFromOpenSta(cfg), "IECO-04 attachFromOpenSta failed");

          const ieco::InstId ub1 = dv.findInst("u_b1");
          const ieco::InstId ub2 = dv.findInst("u_b2");
          const ieco::NetId n2 = dv.findNet("n2");
          const ieco::PinId b1_y = dv.findInstPin(ub1, "Y");
          const ieco::PinId b2_a = dv.findInstPin(ub2, "A");
          const ieco::PinId ff2_d = dv.findInstPin(dv.findInst("u_ff2"), "D");

          ieco::NetRcTree base_rc;
          base_rc.net = n2;
          base_rc.node_pins = {b1_y, b2_a};
          base_rc.node_cap_f = {5e-15, 5e-15};
          base_rc.segments = {{0, 1, 100.0, 4e-15}};

          ieco::NetRcTree trial_rc;
          trial_rc.net = n2;
          trial_rc.node_pins = {b1_y, b2_a};
          trial_rc.node_cap_f = {30e-15, 30e-15};
          trial_rc.segments = {{0, 1, 2000.0, 40e-15}};

          tv.setNetRcTree(base_rc);
          tv.updateIncremental();
          const float base_cap = tv.netTotalCap(n2, ieco::CornerMode::kLate);
          const float base_elm = tv.elmoreDelay(b2_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          const float base_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          const auto base_m = tv.globalMetrics();

          auto verifyRestored = [&](const std::string& label) {
            tv.updateIncremental();
            const float c = tv.netTotalCap(n2, ieco::CornerMode::kLate);
            const float e = tv.elmoreDelay(b2_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const float a = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const auto m = tv.globalMetrics();
            check(std::abs(c - base_cap) < 1e-17f && std::abs(e - base_elm) < 1e-14f &&
                      std::abs(a - base_arr) < 1e-14f &&
                      std::abs(m.setup_wns - base_m.setup_wns) < 1e-14f,
                  "IECO-04 " + label + " leaked trial RC/timing! cap=" + std::to_string(c * 1e15f) +
                      "/" + std::to_string(base_cap * 1e15f) + " elm=" + std::to_string(e * 1e12f) +
                      "/" + std::to_string(base_elm * 1e12f));
            tv.syncFromAuthoritativeSta();
            check(std::abs(tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                           base_arr) < 1e-14f,
                  "IECO-04 " + label + " authoritative STA after rollback must match baseline");
          };

          for (const auto acc : {ieco::TrialAccuracy::kLocalProjection,
                                 ieco::TrialAccuracy::kFullIncremental}) {
            // 16a. Rolled-back move-only + RC trial (enclosing EcoTransaction)
            {
              ieco::EcoTransaction tx(dv);
              ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ub1, 1));
              check(dv.moveInst(ub1, {9000, 0}, ieco::Orient::kN), "IECO-04 moveInst failed");
              tv.setNetRcTree(trial_rc);
              const auto tr = scope.evaluateTrialDetailed(acc);
              check(tr.valid, "IECO-04 move-only trial eval failed");
              check(tv.netTotalCap(n2, ieco::CornerMode::kLate) > base_cap + 40e-15f,
                    "IECO-04 move-only trial must see heavy trial RC during eval");
              tx.rollback();
            }
            verifyRestored(acc == ieco::TrialAccuracy::kLocalProjection ? "move-only local"
                                                                        : "move-only full");

            // 16b. Rolled-back pure RC-only trial (enclosing EcoTransaction rolled back)
            {
              ieco::EcoTransaction tx(dv);
              ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ub1, 1));
              tv.setNetRcTree(trial_rc);
              const auto tr = scope.evaluateTrialDetailed(acc);
              check(tr.valid, "IECO-04 pure-RC trial eval failed");
              tx.rollback();
            }
            verifyRestored(acc == ieco::TrialAccuracy::kLocalProjection ? "pure-RC tx local"
                                                                        : "pure-RC tx full");

            // 16c. Standalone uncommitted pure RC-only TrialScope (no EcoTransaction, no commit)
            {
              ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ub1, 1));
              tv.setNetRcTree(trial_rc);
              const auto tr = scope.evaluateTrialDetailed(acc);
              check(tr.valid, "IECO-04 standalone RC trial eval failed");
            }
            verifyRestored(acc == ieco::TrialAccuracy::kLocalProjection ? "standalone RC local"
                                                                        : "standalone RC full");
          }

          // 16d. Explicit scope.commit() on pure RC-only trial commits cleanly
          {
            ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ub1, 1));
            tv.setNetRcTree(trial_rc);
            const auto tr = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(tr.valid, "IECO-04 explicit commit RC trial eval failed");
            scope.commit();
          }
          tv.updateIncremental();
          const float comm_elm = tv.elmoreDelay(b2_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
          check(comm_elm > base_elm + 50e-12f, "IECO-04 scope.commit() must persist trial RC");
          tv.setNetRcTree(base_rc);
          tv.updateIncremental();

          // 16e. Pre-tx-commit TrialScope destruction order (LocalConeEvaluator commit order)
          {
            ieco::EcoTransaction tx(dv);
            ieco::ScopedCallbackPause pause(sess.eventBus());
            auto scope = std::make_unique<ieco::TimingView::TrialScope>(
                tv, std::span<const ieco::InstId>(&ub1, 1));
            check(dv.moveInst(ub1, {8000, 0}, ieco::Orient::kN), "IECO-04 pre-tx moveInst failed");
            tv.setNetRcTree(trial_rc);
            const auto tr = scope->evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
            check(tr.valid, "IECO-04 pre-tx-commit trial eval failed");
            scope.reset();  // Destroy TrialScope BEFORE tx.commit()!
            tx.commit();
          }
          tv.updateIncremental();
          check(tv.elmoreDelay(b2_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise) >
                    base_elm + 50e-12f,
                "IECO-04 pre-tx-commit TrialScope destruction order must preserve committed move+RC");
          std::cout << "[IECO-04] TrialScope move-only & RC-only rollback/commit parity PASSED\n";
          sess.flushAllAndDetach();
        }

        // --- Test 17 (IECO-05): SPEF *D_NET & *R_NET preservation across sizing & TrialScope ---
        {
          const fs::path sdef = work_dir / "ieco05_spef.def";
          const fs::path ssdc = work_dir / "ieco05_spef.sdc";
          const fs::path dnet_spef = work_dir / "ieco05_dnet.spef";
          const fs::path rnet_spef = work_dir / "ieco05_rnet.spef";
          writeText(sdef, R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN ieco05_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 20000 ) ;
ROW r0 CoreSite 0 0 N DO 160 BY 1 STEP 200 0 ;
COMPONENTS 4 ;
  - u_ff1 DFFX1 + PLACED ( 2000 0 ) N ;
  - u_drv BUFX1 + PLACED ( 6000 0 ) N ;
  - u_load BUFX1 + PLACED ( 12000 0 ) N ;
  - u_ff2 DFFX1 + PLACED ( 16000 0 ) N ;
END COMPONENTS
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 20000 0 ) N ;
END PINS
NETS 6 ;
  - clk ( PIN clk ) ( u_ff1 CK ) ( u_ff2 CK ) + USE CLOCK ;
  - din ( PIN din ) ( u_ff1 D ) + USE SIGNAL ;
  - n1 ( u_ff1 Q ) ( u_drv A ) + USE SIGNAL ;
  - n_wire ( u_drv Y ) ( u_load A ) + USE SIGNAL ;
  - n3 ( u_load Y ) ( u_ff2 D ) + USE SIGNAL ;
  - dout ( u_ff2 Q ) ( PIN dout ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");
          writeText(ssdc, R"SDC(
create_clock -name clk -period 600.0 [get_ports clk]
set_input_transition 15.0 [get_ports {clk din}]
set_input_delay -clock clk 10.0 [get_ports din]
set_output_delay -clock clk 10.0 [get_ports dout]
)SDC");
          writeText(dnet_spef, R"SPEF(*SPEF "IEEE 1481-1998"
*DESIGN "ieco05_top"
*DATE "2026"
*VENDOR "test"
*PROGRAM "test"
*VERSION "1.0"
*DESIGN_FLOW "NETLIST_TYPE_VERILOG"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER []
*T_UNIT 1 PS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET n_wire 0.040
*CONN
*I u_drv:Y O
*I u_load:A I
*CAP
1 u_drv:Y 0.010
2 n_wire:1 0.015
3 u_load:A 0.015
*RES
1 u_drv:Y n_wire:1 600.0
2 n_wire:1 u_load:A 800.0
*END
)SPEF");
          writeText(rnet_spef, R"SPEF(*SPEF "IEEE 1481-1998"
*DESIGN "ieco05_top"
*DATE "2026"
*VENDOR "test"
*PROGRAM "test"
*VERSION "1.0"
*DESIGN_FLOW "NETLIST_TYPE_VERILOG"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER []
*T_UNIT 1 PS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*R_NET n_wire 0.040
*DRIVER u_drv:Y
*CELL BUFX1
*C2_R1_C1 0.012 900.0 0.028
*LOADS
*RC u_load:A 42.5
*END
)SPEF");

          for (bool is_rnet : {false, true}) {
            idb::IdbBuilder b;
            std::vector<std::string> lefs{inc_lef.string()};
            b.buildLef(lefs);
            b.buildDef(sdef.string());
            ieco::EcoSession sess;
            auto& dv = sess.design();
            auto& tv = sess.timing();
            check(dv.attach(b.get_def_service()->get_design(), b.get_def_service()->get_layout()),
                  "IECO-05 attach design failed");
            ieco::OpenStaAttachConfig cfg;
            cfg.max_lib_paths = {inc_lib.string()};
            cfg.sdc_path = ssdc.string();
            check(tv.attachFromOpenSta(cfg), "IECO-05 attachFromOpenSta failed");
            check(tv.readSpef((is_rnet ? rnet_spef : dnet_spef).string(), ieco::CornerMode::kLate),
                  std::string("IECO-05 readSpef failed for ") + (is_rnet ? "R_NET" : "D_NET"));
            tv.updateIncremental();

            const ieco::InstId u_drv = dv.findInst("u_drv");
            const ieco::InstId u_load = dv.findInst("u_load");
            const ieco::NetId n_wire = dv.findNet("n_wire");
            const ieco::PinId drv_y = dv.findInstPin(u_drv, "Y");
            const ieco::PinId load_a = dv.findInstPin(u_load, "A");
            const ieco::PinId ff2_d = dv.findInstPin(dv.findInst("u_ff2"), "D");
            const ieco::MasterId mb1 = dv.findMaster("BUFX1");
            const ieco::MasterId mb2 = dv.findMaster("BUFX2");

            const float base_elm = tv.elmoreDelay(load_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const float base_cap = tv.netTotalCap(n_wire, ieco::CornerMode::kLate);
            const float base_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            check(base_elm > 20e-12f && base_cap > 35e-15f,
                  std::string("IECO-05 baseline SPEF not active for ") + (is_rnet ? "R_NET" : "D_NET"));

            // 17a. Resize load cell u_load (BUFX1 -> BUFX2): SPEF parasitics MUST NOT be wiped!
            check(dv.replaceMaster(u_load, mb2), "IECO-05 load resize failed");
            tv.updateIncremental();
            const float sz_elm = tv.elmoreDelay(load_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const float sz_cap = tv.netTotalCap(n_wire, ieco::CornerMode::kLate);
            const float sz_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            tv.syncFromAuthoritativeSta();
            const float auth_sz_elm = tv.elmoreDelay(load_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            const float auth_sz_arr = tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
            check(sz_elm > 20e-12f && sz_cap > 35e-15f,
                  std::string("IECO-05 load resize wiped SPEF parasitics on ") +
                      (is_rnet ? "R_NET" : "D_NET") + " elm=" + std::to_string(sz_elm * 1e12f));
            if (!is_rnet) {
              // *D_NET keeps ConcreteParasiticNetwork alive and re-reduces with BUFX2's larger pin cap!
              check(sz_elm > base_elm + 10e-12f,
                    "IECO-05 *D_NET load upsize must re-reduce with higher load pin cap");
            } else {
              // *R_NET preserves exact reduced SPEF Elmore delay (42.5ps)!
              check(std::abs(sz_elm - base_elm) < 1e-14f,
                    "IECO-05 *R_NET load upsize must preserve standalone R_NET Elmore delay");
            }
            check(std::abs(sz_elm - auth_sz_elm) < 1e-14f &&
                      std::abs(sz_arr - auth_sz_arr) < 1e-13f,
                  "IECO-05 post-resize SPEF timing must match authoritative STA");

            // Restore u_load to BUFX1
            check(dv.replaceMaster(u_load, mb1), "IECO-05 restore u_load failed");
            tv.updateIncremental();
            check(std::abs(tv.elmoreDelay(load_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise) -
                           base_elm) < 1e-14f,
                  "IECO-05 restoring u_load must recover exact baseline SPEF Elmore delay");

            // 17b. Rolled-back TrialScope overwriting SPEF net via setNetRcTree & clearNetParasitics
            ieco::NetRcTree huge_rc;
            huge_rc.net = n_wire;
            huge_rc.node_pins = {drv_y, load_a};
            huge_rc.node_cap_f = {50e-15, 50e-15};
            huge_rc.segments = {{0, 1, 3000.0, 40e-15}};
            for (const auto acc : {ieco::TrialAccuracy::kLocalProjection,
                                   ieco::TrialAccuracy::kFullIncremental}) {
              for (bool do_clear : {false, true}) {
                {
                  ieco::EcoTransaction tx(dv);
                  ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&u_drv, 1));
                  if (do_clear) {
                    tv.clearNetParasitics(n_wire);
                  } else {
                    tv.setNetRcTree(huge_rc);
                  }
                  const auto tr = scope.evaluateTrialDetailed(acc);
                  check(tr.valid, "IECO-05 trial eval failed");
                  tx.rollback();
                }
                tv.updateIncremental();
                const float rb_elm =
                    tv.elmoreDelay(load_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
                const float rb_cap = tv.netTotalCap(n_wire, ieco::CornerMode::kLate);
                const float rb_arr =
                    tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
                tv.syncFromAuthoritativeSta();
                const float auth_rb_elm =
                    tv.elmoreDelay(load_a, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
                const float auth_rb_arr =
                    tv.pinArrival(ff2_d, ieco::CornerMode::kLate, ieco::RiseFall::kRise);
                check(std::abs(rb_elm - base_elm) < 1e-14f &&
                          std::abs(rb_cap - base_cap) < 1e-17f &&
                          std::abs(rb_arr - base_arr) < 1e-13f &&
                          std::abs(auth_rb_elm - base_elm) < 1e-14f &&
                          std::abs(auth_rb_arr - base_arr) < 1e-13f,
                      std::string("IECO-05 ") + (is_rnet ? "R_NET" : "D_NET") +
                          (do_clear ? " clear" : " setNetRcTree") +
                          " TrialScope rollback lost SPEF! rb_elm=" + std::to_string(rb_elm * 1e12f) +
                          " base_elm=" + std::to_string(base_elm * 1e12f));
              }
            }
            std::cout << "[IECO-05] SPEF " << (is_rnet ? "*R_NET" : "*D_NET")
                      << " resize & TrialScope rollback parity PASSED (base_elm="
                      << base_elm * 1e12f << "ps, post_resize_elm=" << sz_elm * 1e12f << "ps)\n";
            sess.flushAllAndDetach();
          }
        }
      }

      // 18. Detailed kLocalProjection structural FF-launch delta (fb_seq_macro == 0) AND
      //     async set/reset DFF (regSetClr + regClkToQ) local delta parity vs kFullIncremental.
      {
        const auto ar_lef = work_dir / "async_rst.lef";
        const auto ar_lib = work_dir / "async_rst.lib";
        const auto ar_sdc = work_dir / "async_rst.sdc";
        const auto ar_def = work_dir / "async_rst.def";

        writeText(ar_lef, R"LEF(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M1
SITE CoreSite
  CLASS CORE ;
  SIZE 0.2 BY 1.0 ;
END CoreSite
MACRO BUFX1
  CLASS CORE ; SIZE 0.4 BY 1.0 ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END END Y
END BUFX1
MACRO BUFX2
  CLASS CORE ; SIZE 0.6 BY 1.0 ; SITE CoreSite ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.1 0.55 0.2 ; END END Y
END BUFX2
MACRO DFFX1
  CLASS CORE ; SIZE 0.8 BY 1.0 ; SITE CoreSite ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END END D
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.1 0.75 0.2 ; END END Q
END DFFX1
MACRO DFFRSX1
  CLASS CORE ; SIZE 1.0 BY 1.0 ; SITE CoreSite ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.05 0.1 0.15 0.2 ; END END CK
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.1 0.35 0.2 ; END END D
  PIN RN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.45 0.1 0.55 0.2 ; END END RN
  PIN SN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.65 0.1 0.75 0.2 ; END END SN
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.85 0.1 0.95 0.2 ; END END Q
END DFFRSX1
END LIBRARY
)LEF");

        writeText(ar_lib, R"LIB(
library(async_rst_lib) {
  delay_model : table_lookup ;
  time_unit : "1ps" ;
  voltage_unit : "1V" ;
  current_unit : "1mA" ;
  capacitive_load_unit (1, pf) ;
  pulling_resistance_unit : "1kohm" ;
  slew_lower_threshold_pct_rise : 20.0 ;
  slew_upper_threshold_pct_rise : 80.0 ;
  slew_lower_threshold_pct_fall : 20.0 ;
  slew_upper_threshold_pct_fall : 80.0 ;
  input_threshold_pct_rise : 50.0 ;
  input_threshold_pct_fall : 50.0 ;
  output_threshold_pct_rise : 50.0 ;
  output_threshold_pct_fall : 50.0 ;
  lu_table_template(t2x2) {
    variable_1 : input_net_transition ;
    variable_2 : total_output_net_capacitance ;
    index_1 ("10.0, 100.0") ;
    index_2 ("0.005, 0.050") ;
  }
  lu_table_template(c2x2) {
    variable_1 : related_pin_transition ;
    variable_2 : constrained_pin_transition ;
    index_1 ("10.0, 100.0") ;
    index_2 ("10.0, 100.0") ;
  }
  cell(BUFX1) {
    area : 1.0 ;
    pin(A) { direction : input ; capacitance : 0.004 ; }
    pin(Y) {
      direction : output ; function : "A" ; max_capacitance : 0.200 ;
      timing() {
        related_pin : "A" ; timing_sense : positive_unate ;
        cell_rise(t2x2) { values("25.0, 65.0", "35.0, 80.0") ; }
        cell_fall(t2x2) { values("25.0, 65.0", "35.0, 80.0") ; }
        rise_transition(t2x2) { values("15.0, 55.0", "20.0, 65.0") ; }
        fall_transition(t2x2) { values("15.0, 55.0", "20.0, 65.0") ; }
      }
    }
  }
  cell(BUFX2) {
    area : 2.0 ;
    pin(A) { direction : input ; capacitance : 0.020 ; }
    pin(Y) {
      direction : output ; function : "A" ; max_capacitance : 0.400 ;
      timing() {
        related_pin : "A" ; timing_sense : positive_unate ;
        cell_rise(t2x2) { values("15.0, 35.0", "22.0, 45.0") ; }
        cell_fall(t2x2) { values("15.0, 35.0", "22.0, 45.0") ; }
        rise_transition(t2x2) { values("10.0, 30.0", "14.0, 38.0") ; }
        fall_transition(t2x2) { values("10.0, 30.0", "14.0, 38.0") ; }
      }
    }
  }
  cell(DFFX1) {
    area : 4.0 ;
    ff(IQ, IQN) { clocked_on : "CK" ; next_state : "D" ; }
    pin(CK) { direction : input ; clock : true ; capacitance : 0.005 ; }
    pin(D) {
      direction : input ; capacitance : 0.003 ;
      timing() {
        related_pin : "CK" ; timing_type : setup_rising ;
        rise_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
        fall_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
      }
      timing() {
        related_pin : "CK" ; timing_type : hold_rising ;
        rise_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
        fall_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
      }
    }
    pin(Q) {
      direction : output ; function : "IQ" ;
      timing() {
        related_pin : "CK" ; timing_type : rising_edge ;
        cell_rise(t2x2) { values("40.0, 90.0", "50.0, 105.0") ; }
        cell_fall(t2x2) { values("40.0, 90.0", "50.0, 105.0") ; }
        rise_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
        fall_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
      }
    }
  }
  cell(DFFRSX1) {
    area : 5.0 ;
    ff(IQ, IQN) { clocked_on : "CK" ; next_state : "D" ; clear : "!RN" ; preset : "!SN" ; }
    pin(CK) { direction : input ; clock : true ; capacitance : 0.005 ; }
    pin(D) {
      direction : input ; capacitance : 0.003 ;
      timing() {
        related_pin : "CK" ; timing_type : setup_rising ;
        rise_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
        fall_constraint(c2x2) { values("10.0, 12.0", "12.0, 15.0") ; }
      }
      timing() {
        related_pin : "CK" ; timing_type : hold_rising ;
        rise_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
        fall_constraint(c2x2) { values("5.0, 5.0", "5.0, 5.0") ; }
      }
    }
    pin(RN) { direction : input ; capacitance : 0.004 ; }
    pin(SN) { direction : input ; capacitance : 0.004 ; }
    pin(Q) {
      direction : output ; function : "IQ" ;
      timing() {
        related_pin : "CK" ; timing_type : rising_edge ;
        cell_rise(t2x2) { values("45.0, 95.0", "55.0, 110.0") ; }
        cell_fall(t2x2) { values("45.0, 95.0", "55.0, 110.0") ; }
        rise_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
        fall_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
      }
      timing() {
        related_pin : "RN" ; timing_type : clear ; timing_sense : positive_unate ;
        cell_fall(t2x2) { values("42.0, 92.0", "52.0, 107.0") ; }
        fall_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
      }
      timing() {
        related_pin : "SN" ; timing_type : preset ; timing_sense : negative_unate ;
        cell_rise(t2x2) { values("42.0, 92.0", "52.0, 107.0") ; }
        rise_transition(t2x2) { values("18.0, 50.0", "24.0, 60.0") ; }
      }
    }
  }
}
)LIB");

        writeText(ar_sdc, R"SDC(
sta::set_preset_clr_arcs_enabled 1
create_clock -name clk -period 150.0 [get_ports clk]
set_input_delay -clock clk 10.0 [get_ports din]
set_input_delay -clock clk 5.0 [get_ports rst_n]
set_input_delay -clock clk 5.0 [get_ports set_n]
set_output_delay -clock clk 10.0 [get_ports dout]
)SDC");

        writeText(ar_def, R"DEF(
VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN async_rst_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW r0 CoreSite 0 0 N DO 80 BY 1 STEP 200 0 ;
ROW r1 CoreSite 0 2000 N DO 80 BY 1 STEP 200 0 ;
COMPONENTS 7 ;
  - u_ff_plain DFFX1 + PLACED ( 1000 0 ) N ;
  - u_bp1 BUFX2 + PLACED ( 3000 0 ) N ;
  - u_ff_cap1 DFFX1 + PLACED ( 6000 0 ) N ;
  - u_ff_ar DFFRSX1 + PLACED ( 1000 2000 ) N ;
  - u_ba1 BUFX2 + PLACED ( 3000 2000 ) N ;
  - u_ba2 BUFX2 + PLACED ( 5000 2000 ) N ;
  - u_ff_cap2 DFFX1 + PLACED ( 7000 2000 ) N ;
END COMPONENTS
PINS 5 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 2000 ) N ;
  - rst_n + NET rst_n + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 4000 ) N ;
  - set_n + NET set_n + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 0 6000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 100 100 ) + FIXED ( 12000 2000 ) N ;
END PINS
NETS 10 ;
  - clk ( PIN clk ) ( u_ff_plain CK ) ( u_ff_cap1 CK ) ( u_ff_ar CK ) ( u_ff_cap2 CK ) + USE CLOCK ;
  - din ( PIN din ) ( u_ff_plain D ) ( u_ff_ar D ) + USE SIGNAL ;
  - rst_n ( PIN rst_n ) ( u_ff_ar RN ) + USE SIGNAL ;
  - set_n ( PIN set_n ) ( u_ff_ar SN ) + USE SIGNAL ;
  - n_pq ( u_ff_plain Q ) ( u_bp1 A ) + USE SIGNAL ;
  - n_bp1 ( u_bp1 Y ) ( u_ff_cap1 D ) + USE SIGNAL ;
  - n_aq ( u_ff_ar Q ) ( u_ba1 A ) + USE SIGNAL ;
  - n_ba1 ( u_ba1 Y ) ( u_ba2 A ) + USE SIGNAL ;
  - n_ba2 ( u_ba2 Y ) ( u_ff_cap2 D ) + USE SIGNAL ;
  - dout ( u_ff_cap2 Q ) ( PIN dout ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF");

        idb::IdbBuilder ar_builder;
        std::vector<std::string> ar_lefs{ar_lef.string()};
        ar_builder.buildLef(ar_lefs);
        ar_builder.buildDef(ar_def.string());
        ieco::EcoSession sess_ar;
        auto& adv = sess_ar.design();
        auto& atv = sess_ar.timing();
        check(adv.attach(ar_builder.get_def_service()->get_design(),
                         ar_builder.get_def_service()->get_layout()),
              "async_rst test attach failed");
        ieco::OpenStaAttachConfig ar_cfg;
        ar_cfg.max_lib_paths = {ar_lib.string()};
        ar_cfg.sdc_path = ar_sdc.string();
        check(atv.attachFromOpenSta(ar_cfg), "async_rst attachFromOpenSta failed");
        atv.updateIncremental();

        const ieco::InstId u_ff_plain = adv.findInst("u_ff_plain");
        const ieco::InstId u_bp1 = adv.findInst("u_bp1");
        const ieco::InstId u_ff_ar = adv.findInst("u_ff_ar");
        const ieco::InstId u_ba1 = adv.findInst("u_ba1");
        const ieco::MasterId mb1 = adv.findMaster("BUFX1");
        const ieco::NetId n_pq = adv.findNet("n_pq");
        const ieco::NetId n_aq = adv.findNet("n_aq");
        const ieco::NetId n_rst = adv.findNet("rst_n");
        const ieco::PinId ubp1_a = adv.findInstPin(u_bp1, "A");
        const ieco::PinId uba1_a = adv.findInstPin(u_ba1, "A");
        const ieco::PinId uff_ar_rn = adv.findInstPin(u_ff_ar, "RN");

        // 18a. evaluateTrialDetailed(kLocalProjection) on structural mutation with FF PI stays
        //      kLocalProjection with fb_seq_macro == 0 and agrees with kFullIncremental.
        {
          const uint64_t fb_before = atv.trialEvalStats().fb_seq_macro;
          ieco::ScopedCallbackPause pause(sess_ar.eventBus());
          ieco::EcoTransaction tx(adv);
          ieco::TimingView::TrialScope scope(atv, std::span<const ieco::InstId>(&u_ff_plain, 1));
          const auto ins = adv.insertBuffer(n_pq, std::span<const ieco::PinId>(&ubp1_a, 1), mb1);
          check(ins.ok(), "18a insertBuffer failed");
          atv.markDirtyNet(n_pq);
          atv.markDirtyNet(ins.output_net);
          const auto local_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          const uint64_t fb_after = atv.trialEvalStats().fb_seq_macro;
          check(local_r.valid && local_r.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                "18a evaluateTrialDetailed(kLocalProjection) on FF PI structural edit must stay kLocalProjection");
          check(fb_after == fb_before,
                "18a evaluateTrialDetailed(kLocalProjection) must not increment fb_seq_macro");
          const auto full_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(std::abs(local_r.metrics.setup_wns - full_r.metrics.setup_wns) < 3e-12f &&
                    std::abs(local_r.metrics.hold_wns - full_r.metrics.hold_wns) < 3e-12f,
                "18a FF PI structural kLocalProjection must match kFullIncremental");
          tx.rollback();
        }

        // 18b. Async-set/reset DFF (regSetClr + regClkToQ active) structural mutation on Q stays
        //      kLocalProjection (fb_seq_macro == 0) with accurate delta parity vs kFullIncremental.
        {
          const uint64_t fb_before = atv.trialEvalStats().fb_seq_macro;
          ieco::ScopedCallbackPause pause(sess_ar.eventBus());
          ieco::EcoTransaction tx(adv);
          ieco::TimingView::TrialScope scope(atv, std::span<const ieco::InstId>(&u_ff_ar, 1));
          const auto ins = adv.insertBuffer(n_aq, std::span<const ieco::PinId>(&uba1_a, 1), mb1);
          check(ins.ok(), "18b insertBuffer failed");
          atv.markDirtyNet(n_aq);
          atv.markDirtyNet(ins.output_net);
          const auto local_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          const uint64_t fb_after = atv.trialEvalStats().fb_seq_macro;
          check(local_r.valid && local_r.actual_accuracy == ieco::TrialAccuracy::kLocalProjection,
                "18b async-set/reset DFF structural edit on Q must stay kLocalProjection");
          check(fb_after == fb_before,
                "18b async-set/reset DFF structural edit on Q must have fb_seq_macro == 0");
          const auto full_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(std::abs(local_r.metrics.setup_wns - full_r.metrics.setup_wns) < 3e-12f &&
                    std::abs(local_r.metrics.hold_wns - full_r.metrics.hold_wns) < 3e-12f,
                "18b async-set/reset DFF kLocalProjection must match kFullIncremental");
          tx.rollback();
        }

        // 18c. Async-set/reset DFF non-structural downstream resize stays kLocalProjection.
        {
          const uint64_t fb_before = atv.trialEvalStats().fb_seq_macro;
          ieco::EcoTransaction tx(adv);
          ieco::TimingView::TrialScope scope(atv, std::span<const ieco::InstId>(&u_ba1, 1));
          check(adv.replaceMaster(u_ba1, mb1), "18c replaceMaster failed");
          const auto local_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          const uint64_t fb_after = atv.trialEvalStats().fb_seq_macro;
          check(local_r.valid && local_r.actual_accuracy == ieco::TrialAccuracy::kLocalProjection &&
                    fb_after == fb_before,
                "18c async-set/reset DFF downstream resize must stay kLocalProjection");
          const auto full_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(std::abs(local_r.metrics.setup_wns - full_r.metrics.setup_wns) < 3e-12f &&
                    std::abs(local_r.metrics.hold_wns - full_r.metrics.hold_wns) < 3e-12f,
                "18c async-set/reset DFF downstream resize parity failed");
          tx.rollback();
        }

        // 18d. Mutating the async reset pin (RN) itself must NOT use stale seq-launch delta.
        {
          ieco::ScopedCallbackPause pause(sess_ar.eventBus());
          ieco::EcoTransaction tx(adv);
          ieco::TimingView::TrialScope scope(atv, std::span<const ieco::InstId>(&u_ff_ar, 1));
          const auto ins = adv.insertBuffer(n_rst, std::span<const ieco::PinId>(&uff_ar_rn, 1), mb1);
          check(ins.ok(), "18d insertBuffer on rst_n failed");
          atv.markDirtyNet(n_rst);
          atv.markDirtyNet(ins.output_net);
          const auto local_r = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          check(local_r.valid && local_r.actual_accuracy == ieco::TrialAccuracy::kFullIncremental,
                "18d locally mutating async reset pin RN must fall back to kFullIncremental");
          tx.rollback();
        }
        sess_ar.flushAllAndDetach();
      }
    }

    sess_opensta.flushAllAndDetach();
    sess_ista.flushAllAndDetach();
    fs::remove_all(work_dir);
    std::cout << "ieco_opensta_inc_test PASSED\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    fs::remove_all(work_dir);
    return 1;
  }
}
