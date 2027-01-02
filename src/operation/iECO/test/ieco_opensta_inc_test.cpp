// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "STAInterface.hpp"
#include "idm.h"
#include "ieco/eco_session.hpp"
#include "ieco_cell_classification.hpp"

namespace ieco::opensta_detail {
uint64_t debugIncrementalUpdateCount();
uint64_t debugArrivalUpdateCount();
}  // namespace ieco::opensta_detail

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

void testOpaqueEtmCorners(const fs::path& work_dir) {
  using namespace ieco::test;
  const auto lef = work_dir / "macro.lef", def = work_dir / "macro.def", sdc = work_dir / "macro.sdc";
  const auto max = work_dir / "macro.lib", min = work_dir / "macro_min.lib";
  writeText(lef, checkCoverageLef(R"LEF(MACRO ETM
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN data_in_5 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END data_in_5
  PIN data_in_6 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END data_in_6
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END ETM
)LEF"));
  writeText(def, kCheckCoverageDef);
  writeText(sdc, kCheckCoverageSdc);
  idb::IdbBuilder builder;
  std::vector<std::string> lefs{(work_dir / "tech.lef").string(), lef.string()};
  builder.buildLef(lefs);
  builder.buildDef(def.string());
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attach(builder.get_def_service()->get_design(), builder.get_def_service()->get_layout()), "attach ETM design");
  const auto mid = dv.findMaster("ETM");
  const auto setup = checkConstraints("setup_rising"), hold = checkConstraints("hold_rising");
  const auto launch = checkTimingArc("CK", "rising_edge");
  const auto pulse = R"LIB(      timing () { related_pin : "CK"; timing_type : min_pulse_width;
        rise_constraint (scalar) { values ("10"); }
        fall_constraint (scalar) { values ("10"); }
      }
)LIB";
  auto cell = [](const std::string& d5, const std::string& d6, const std::string& propagation,
                 const std::string& width = "", bool macro = true) {
    std::string text = "  cell (ETM) {\n";
    if (macro) text += "    is_macro_cell : true;\n";
    return text + "    pin (CK) { direction : input; clock : true;\n" + width + "    }\n" +
           "    pin (data_in_5) { direction : input;\n" + d5 + "    }\n" +
           "    pin (data_in_6) { direction : input;\n" + d6 + "    }\n" +
           "    pin (Q) { direction : output;\n" + propagation + "    }\n  }\n";
  };
  auto attach = [&](const std::string& late, const std::string& early, bool overlay = false) {
    writeText(max, checkCoverageLib("macro_max", false, CheckCoverage::kBoth, 20, late));
    writeText(min, checkCoverageLib("macro_min", false, CheckCoverage::kBoth, 20, early));
    ieco::OpenStaAttachConfig cfg;
    cfg.sdc_path = sdc.string();
    cfg.link_lib_paths = cfg.max_lib_paths = {max.string()};
    if (overlay) cfg.min_lib_paths.push_back(max.string());
    cfg.min_lib_paths.push_back(min.string());
    return tv.attachFromOpenSta(cfg);
  };
  const auto late = cell("", setup, launch);
  const auto early = cell("", "      capacitance : 0.02;\n" + hold, launch);
  check(attach(late, early) && tv.hasDualCorner() && tv.isMasterMacro(mid) && tv.isMasterSequential(mid),
        "accept split setup/hold ETM models");
  const auto cap = tv.masterPinCap(mid, "data_in_6", ieco::CornerMode::kEarly);
  check(cap > 0 && attach(late, early, true) && tv.masterPinCap(mid, "data_in_6", ieco::CornerMode::kEarly) == cap &&
            tv.masterPinCap(mid, "data_in_6", ieco::CornerMode::kLate) != cap,
        "last min library overrides the base ETM");
  check(attach(late, cell(setup, "", launch)), "accept corner-specific ETM setup pins");
  check(!attach(late, cell("", setup, checkTimingArc("CK", "rising_edge", 20, false))),
        "reject ETM with a missing falling output transition");
  check(!attach(late, cell("", setup, launch, pulse)), "reject different ETM pulse width coverage");
  check(!attach(cell("", setup, ""), cell("", "", "")), "reject check-only ETM losing all sequential checks");
  check(!attach(cell("", setup + hold, launch, "", false), cell("", setup, launch, "", false)),
        "reject non-macro missing hold");
}

void testLinkAndCornerChecks(const fs::path& work_dir) {
  using namespace ieco::test;
  const auto lef = work_dir / "checks.lef", def = work_dir / "checks.def", sdc = work_dir / "checks.sdc";
  const auto link = work_dir / "checks_link.lib", max = work_dir / "checks_max.lib", min = work_dir / "checks_min.lib";
  const auto plain = work_dir / "checks_plain.lib", missing = work_dir / "checks_missing.lib";
  const auto buffered = work_dir / "checks_buffered.lib", modes = work_dir / "checks_modes.lib";
  const auto changed_enable = work_dir / "checks_oe2.lib";
  std::string icg_lef;
  for (const std::string name : {"ICG_A", "ICG_B"}) {
    icg_lef += "MACRO " + name + R"LEF(
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END E
  PIN TE DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END TE
  PIN ECK DIRECTION OUTPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END ECK
END )LEF" + name + "\n";
  }
  auto icgs = [](bool change_hold, bool change_mode = false) {
    std::string cells;
    for (const std::string name : {"ICG_A", "ICG_B"}) {
      cells += "  cell (" + name + R"LIB() {
    clock_gating_integrated_cell : "latch_posedge";
    latch (IQ, IQN) { enable : "!CK"; data_in : "E"; }
    mode_definition (test_mode) {
      mode_value (normal) { when : "!TE"; }
      mode_value (scan) { when : "TE"; }
    }
    pin (CK) { direction : input; clock : true; clock_gate_clock_pin : true; }
    pin (TE) { direction : input; }
    pin (E) { direction : input; clock_gate_enable_pin : true;
)LIB";
      cells += checkConstraints("setup_rising");
      auto hold = checkConstraints(change_hold && name == "ICG_B" ? "hold_falling" : "hold_rising");
      const std::string mode = change_mode && name == "ICG_B" ? "scan" : "normal";
      hold.insert(hold.find('\n'), " mode (test_mode, " + mode + ");");
      cells += hold;
      cells += R"LIB(    }
    pin (ECK) { direction : output; clock_gate_out_pin : true; function : "CK & IQ";
)LIB" + checkTimingArc("CK", "combinational") + "    }\n  }\n";
    }
    return cells;
  };
  for (const std::string name : {"M_UNMODELED", "M_LINK_ONLY", "M_MAX_ONLY"}) {
    icg_lef += "MACRO " + name + R"LEF(
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END )LEF" + name + "\n";
  }
  writeText(lef, checkCoverageLef(icg_lef + R"LEF(MACRO DUAL_EN
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN OE1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END OE1
  PIN OE2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END OE2
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Z
END DUAL_EN
MACRO FILLER
  CLASS CORE SPACER ; SIZE 1 BY 1 ; SITE core ;
END FILLER
)LEF"));
  auto dual_enable = [](const std::string& source) {
    return R"LIB(  cell (DUAL_EN) {
    pin (A) { direction : input; }
    pin (OE1) { direction : input; }
    pin (OE2) { direction : input; }
    pin (Z) { direction : output; function : "A";
)LIB" + checkTimingArc(source, "three_state_enable") + "    }\n  }\n";
  };
  const auto oe1 = dual_enable("OE1") + icgs(false);
  std::string design = kCheckCoverageDef;
  design.replace(design.find("COMPONENTS 3 ;"), std::string_view("COMPONENTS 3 ;").size(),
                 "COMPONENTS 4 ;\n  - u_fill FILLER + PLACED ( 7000 0 ) N ;");
  writeText(def, design);
  writeText(sdc, kCheckCoverageSdc);
  auto buffer = [](const std::string& name) {
    return "  cell (" + name + R"LIB() {
    pin (A) { direction : input; }
    pin (Y) { direction : output; function : "A"; }
  }
)LIB";
  };
  writeText(link, checkCoverageLib("link_checks", true, CheckCoverage::kBoth, 30, oe1 + buffer("M_LINK_ONLY")));
  writeText(max, checkCoverageLib("max_checks", true, CheckCoverage::kBoth, 20, oe1 + buffer("M_MAX_ONLY")));
  writeText(changed_enable, checkCoverageLib("oe2_checks", true, CheckCoverage::kBoth, 20, dual_enable("OE2") + icgs(false)));
  writeText(plain, checkCoverageLib("plain_checks", false, CheckCoverage::kBoth, 20, oe1));
  writeText(buffered, checkCoverageLib("buffer_checks", false, CheckCoverage::kBoth, 20, oe1,
                                       checkTimingArc("A", "combinational")));
  writeText(modes, checkCoverageLib("mode_checks", false, CheckCoverage::kBoth, 20,
                                    dual_enable("OE1") + icgs(false, true)));
  writeText(missing, checkCoverageLib("missing_checks", true, CheckCoverage::kMissingHold, 20, oe1));
  writeText(min, checkCoverageLib("min_checks", true, CheckCoverage::kRiseOnlyHold, 20, dual_enable("OE1") + icgs(true)));

  idb::IdbBuilder builder;
  std::vector<std::string> lefs{(work_dir / "tech.lef").string(), lef.string()};
  builder.buildLef(lefs);
  builder.buildDef(def.string());
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attach(builder.get_def_service()->get_design(), builder.get_def_service()->get_layout()),
        "attach reference-library test design");
  const auto ff = dv.findInst("u_ff_b");
  const auto filler = dv.findInst("u_fill");
  check(dv.isInstAlive(filler) && dv.instPins(filler).empty(), "physical filler has no signal pins");
  const auto y = dv.findInstPin(dv.findInst("u_buf"), "Y");
  check(dv.isInstAlive(ff) && !dv.isInstSequential(ff), "signal CK uses LEF fallback before attach");
  ieco::OpenStaAttachConfig cfg;
  cfg.link_lib_paths = {link.string()};
  cfg.sdc_path = sdc.string();
  auto reject = [&](const std::string& reason) {
    check(!tv.attachFromOpenSta(cfg) && !tv.isAttached(), "reject " + reason);
    check(!dv.isInstSequential(ff), "no sequential override after " + reason);
  };
  cfg.max_lib_paths = {plain.string()};
  reject("link-only three-state enable arc");
  cfg.max_lib_paths = {missing.string()};
  reject("link-only hold check");
  cfg.max_lib_paths = {changed_enable.string()};
  reject("DUAL_EN/Z three-state enable changed from OE1 to OE2");
  cfg.max_lib_paths = {max.string()};
  check(tv.attachFromOpenSta(cfg) && tv.isAttached(), "allow different link delays and a filler absent from Liberty");
  check(dv.isInstSequential(ff) && tv.isPinThreeState(y) && !tv.isPinThreeState(dv.findInstPin(dv.findInst("u_buf"), "A")),
        "compatible reference preserves FF and three-state pin roles");
  checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", true);
  checkSequentialPair(dv, tv, check, "ICG_A", "ICG_B", true);

  check(tv.isMasterThreeState(dv.findMaster("DUAL_EN")), "load arc-only OE1 -> Z");
  cfg.min_lib_paths = {missing.string()};
  reject("missing early hold check with compatible link and setup libraries");
  cfg.min_lib_paths = {plain.string()};
  reject("incompatible reference and early three-state ports");
  cfg.link_lib_paths = cfg.max_lib_paths;
  cfg.min_lib_paths = {missing.string()};
  reject("missing early hold check when the explicit link and setup paths match");
  cfg.max_lib_paths = {buffered.string()};
  cfg.link_lib_paths = cfg.max_lib_paths;
  cfg.min_lib_paths.clear();
  check(tv.attachFromOpenSta(cfg) && tv.isMasterBuffer(dv.findMaster("LINK_BUF")), "attach timed LINK_BUF");
  cfg.min_lib_paths = {plain.string()};
  reject("missing early LINK_BUF A -> Y propagation arc with explicit link equal to setup");
  cfg.link_lib_paths.clear();
  cfg.min_lib_paths.clear();
  cfg.max_lib_paths = {modes.string()};
  check(tv.attachFromOpenSta(cfg) && tv.isMasterClockGating(dv.findMaster("ICG_A")) &&
            tv.isMasterClockGating(dv.findMaster("ICG_B")), "attach ICGs with different hold modes");
  checkSequentialPair(dv, tv, check, "ICG_A", "ICG_B", false);
  cfg.max_lib_paths = {plain.string()};
  cfg.min_lib_paths = {min.string()};
  check(tv.attachFromOpenSta(cfg) && tv.hasDualCorner(), "attach unequal early hold coverage");
  checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", false);
  for (const std::string name : {"ICG_A", "ICG_B"}) {
    const auto mid = dv.findMaster(name);
    check(tv.isMasterClockGating(mid) && tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid},
          name + " must be isolated by early hold polarity");
  }
  check(tv.isPinThreeState(y) && !tv.isMasterBuffer(dv.findMaster("LINK_BUF")), "early-only three-state output");

  auto write_ff = [&](const std::string& library, bool change_b) {
    auto lib = checkCoverageLib(library, false, CheckCoverage::kBoth);
    for (const std::string name : {"DFF_MIN_A", "DFF_MIN_B"}) {
      const auto cell = lib.find("  cell (" + name + ")");
      const auto ff = lib.find("ff (IQ, IQN)", cell);
      const std::string var1 = change_b && name == "DFF_MIN_B" ? "H" : "L";
      lib.insert(lib.find('}', ff), R"(clear : "SE"; preset : "D"; clear_preset_var1 : )" + var1 + "; clear_preset_var2 : H; ");
    }
    const auto path = work_dir / (library + ".lib");
    writeText(path, lib);
    return path.string();
  };
  cfg.max_lib_paths = {write_ff("cp_max", false)};
  cfg.min_lib_paths = {write_ff("cp_min", false)};
  check(tv.attachFromOpenSta(cfg) && tv.hasDualCorner(), "attach matching clear/preset models");
  checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", true);
  cfg.min_lib_paths = {write_ff("cp_min_changed", true)};
  check(tv.attachFromOpenSta(cfg) && tv.hasDualCorner(), "attach changed early clear_preset_var1");
  checkSequentialPair(dv, tv, check, "DFF_MIN_A", "DFF_MIN_B", false);
  for (const std::string name : {"DFF_MIN_A", "DFF_MIN_B"}) {
    const auto mid = dv.findMaster(name);
    check(tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid}, name + " must be isolated by early clear_preset_var1");
  }
  cfg.link_lib_paths = cfg.max_lib_paths;
  reject("early clear_preset_var1 differs from link library");

  cfg.link_lib_paths = {link.string()};
  cfg.max_lib_paths = {max.string()};
  cfg.min_lib_paths.clear();
  auto attach = [&] {
    check(tv.attachFromOpenSta(cfg) && dv.isInstSequential(dv.findInst("u_ff_b")),
          "unused signal masters do not block explicit link");
  };
  auto detached = [&](const std::string& operation) {
    check(!tv.isAttached() && !dv.isInstSequential(dv.findInst("u_ff_b")),
          operation + " must detach and restore LEF classification");
  };
  attach();
  const auto spacer = dv.createInst("u_spacer", dv.findMaster("FILLER"), {8000, 0});
  check(dv.isInstAlive(spacer) && dv.instPins(spacer).empty(), "insert a physical-only spacer");
  tv.updateIncremental();
  check(tv.isAttached(), "new spacer survives incremental sync");
  tv.syncFromAuthoritativeSta();
  check(tv.isAttached(), "new spacer survives full sync");

  const auto existing = dv.findInst("u_buf"), original = dv.instMaster(existing);
  for (const std::string name : {"M_UNMODELED", "M_LINK_ONLY", "M_MAX_ONLY"}) {
    const auto mid = dv.findMaster(name);
    const auto inst = dv.createInst("u_" + name, mid, {9000, 0});
    check(dv.isInstAlive(inst) && !dv.instPins(inst).empty(), "insert " + name);
    tv.updateIncremental();
    detached("create " + name);
    check(dv.destroyInst(inst), "destroy " + name);
    attach();
    check(dv.replaceMaster(existing, mid), "replace with " + name);
    tv.updateIncremental();
    detached("replace with " + name);
    check(dv.replaceMaster(existing, original), "restore modeled buffer");
    attach();
  }

  const auto unmodeled = dv.findMaster("M_UNMODELED");
  auto pausedReplace = [&] {
    ieco::ScopedCallbackPause pause(session.eventBus());
    check(dv.replaceMaster(existing, unmodeled), "replace with callbacks paused");
  };
  for (bool elmore : {false, true}) {
    {
      ieco::TimingView::TrialScope trial(tv, {});
      ieco::ScopedCallbackPause pause(session.eventBus());
      ieco::EcoTransaction tx(dv);
      pausedReplace();
      if (elmore) (void)tv.elmoreDelay(dv.findInstPin(existing, "A"), ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      else (void)tv.pinMaxSlewLimit(y);
      detached("paused trial query before evaluation");
      tx.rollback();
    }
    attach();
  }
  for (const std::string op : {"incremental update", "slack query", "metrics query", "unseeded trial",
                               "slew limit", "total cap", "Elmore", "clock pin", "clock net", "startpoint",
                               "endpoint", "fanin", "all endpoints", "measured endpoints"}) {
    tv.updateIncremental();
    if (op == "unseeded trial") {
      const auto seed = dv.findInst("u_ff_b");
      ieco::TimingView::TrialScope trial(tv, std::span<const ieco::InstId>(&seed, 1));
      pausedReplace();
      check(!trial.evaluateTrialDetailed().valid, "paused unmodeled replacement must invalidate trial");
    } else {
      pausedReplace();
      if (op == "incremental update") tv.updateIncremental();
      else if (op == "slack query") (void)tv.pinWorstSlack(dv.findInstPin(existing, "Y"), ieco::CornerMode::kLate);
      else if (op == "slew limit") (void)tv.pinMaxSlewLimit(y);
      else if (op == "total cap") (void)tv.netTotalCap(dv.pinNet(y), ieco::CornerMode::kLate);
      else if (op == "Elmore") (void)tv.elmoreDelay(dv.findInstPin(existing, "A"), ieco::CornerMode::kLate, ieco::RiseFall::kRise);
      else if (op == "clock pin") (void)tv.isClockPin(y);
      else if (op == "clock net") (void)tv.isClockNet(dv.pinNet(y));
      else if (op == "startpoint") (void)tv.isStartpointPin(y);
      else if (op == "endpoint") (void)tv.isEndpointPin(y);
      else if (op == "fanin") (void)tv.pinFaninArcs(y, ieco::CornerMode::kLate);
      else if (op == "all endpoints") (void)tv.allEndpointPins();
      else if (op == "measured endpoints") (void)tv.measuredEndpointPins();
      else (void)tv.globalMetrics();
    }
    detached("paused replacement before " + op);
    check(dv.replaceMaster(existing, original), "restore modeled buffer after " + op);
    attach();
  }
  {
    ieco::ScopedCallbackPause pause(session.eventBus());
    check(dv.isInstAlive(dv.createInst("paused", unmodeled, {9000, 0})), "insert with callbacks paused");
  }
  tv.syncFromAuthoritativeSta();
  detached("paused insertion during full sync");
  check(dv.destroyInst(dv.findInst("paused")), "remove paused insertion");
  attach();
  {
    ieco::TimingView::TrialScope trial(tv, std::span<const ieco::InstId>(&existing, 1));
    check(dv.replaceMaster(existing, unmodeled), "replace during trial");
    check(!trial.evaluateTrialDetailed().valid, "invalid trial must return without touching a detached frame");
    detached("trial replacement");
  }
  check(dv.replaceMaster(existing, original), "restore buffer after trial");
  attach();
  struct ResyncObserver : ieco::DesignEventListener {
    int calls = 0;
    void onFullResync() override { ++calls; }
  } first, second;
  session.eventBus().subscribe(&first);
  session.eventBus().subscribe(&second);
  check(dv.isInstAlive(dv.createInst("resync", unmodeled, {9000, 0})) && dv.flushToIdb() && dv.resyncFromIdb(),
        "resync a live unmodeled master from iDB");
  session.eventBus().unsubscribe(&first);
  session.eventBus().unsubscribe(&second);
  check(first.calls == 1 && second.calls == 1, "detachment must preserve other listeners during resync");
  detached("iDB resync");
}

void checkSequentialOutputFunctions(const fs::path& work_dir, ieco::DesignView& dv,
                                    ieco::TimingView& tv, ieco::OpenStaAttachConfig cfg) {
  using namespace ieco::test;
  // Keep both ff groups and the complete setup/hold tables identical. Vary only Q's function.
  auto write_library = [&](const std::string& library, bool with_function) {
    auto lib = classificationLib(library);
    for (const std::string name : {"DFF_SIGCLK", "DFF_CLK"}) {
      const auto cell = lib.find("  cell (" + name + ")");
      const auto start = lib.find("      timing ()", cell);
      const auto end = lib.find("  cell (", start);
      const std::string q = with_function ? " function : \"IQ\";" : "";
      lib.replace(start, end - start, checkConstraints("setup_rising") + checkConstraints("hold_rising") +
                  "    }\n    pin (Q) { direction : output;" + q + " }\n  }\n");
    }
    const auto path = work_dir / (library + ".lib");
    writeText(path, lib);
    return path.string();
  };
  const auto opaque = write_library("opaque_q", false);
  cfg.max_lib_paths = {write_library("explicit_q_max", true)};
  cfg.min_lib_paths = {write_library("explicit_q_min", true)};
  check(tv.attachFromOpenSta(cfg) && tv.hasDualCorner(), "attach two explicit Q models");
  checkSequentialPair(dv, tv, check, "DFF_SIGCLK", "DFF_CLK", true);

  auto check_isolated = [&] {
    checkSequentialPair(dv, tv, check, "DFF_SIGCLK", "DFF_CLK", false);
    for (const auto* name : {"DFF_SIGCLK", "DFF_CLK"}) {
      const auto mid = dv.findMaster(name);
      check(tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid}, std::string(name) + " has opaque Q");
    }
  };
  cfg.min_lib_paths = {opaque};
  check(tv.attachFromOpenSta(cfg) && tv.hasDualCorner(), "attach missing Q functions only in min corner");
  check_isolated();
  cfg.max_lib_paths = {opaque};
  cfg.min_lib_paths.clear();
  check(tv.attachFromOpenSta(cfg) && !tv.hasDualCorner(), "attach single corner without Q functions");
  check_isolated();
  tv.detach();
}

void checkSequentialOverrideReload(const fs::path& work_dir, ieco::DesignView& dv,
                                   ieco::TimingView& tv_a, const ieco::OpenStaAttachConfig& cfg) {
  const auto min_lib = work_dir / "classification_min.lib";
  const auto comb_lib = work_dir / "classification_comb.lib";
  writeText(min_lib, ieco::test::classificationLib("classification_min", /*asymmetric_min=*/true));
  // B overrides both DFFs as combinational. LEF alone marks only DFF_CLK sequential.
  auto comb = ieco::test::classificationLib("classification_comb");
  for (const std::string name : {"DFF_SIGCLK", "DFF_CLK"}) {
    const auto start = comb.find("  cell (" + name + ")");
    const auto next = comb.find("  cell (", start + 1);
    comb.replace(start, next - start, "  cell (" + name + R"LIB() {
    pin (CK) { direction : input; }
    pin (D) { direction : input; }
    pin (Q) { direction : output; function : "D"; }
  }
)LIB");
  }
  writeText(comb_lib, comb);
  auto cfg_b = cfg;
  cfg_b.max_lib_paths = {comb_lib.string()};
  ieco::TimingView tv_b(dv, dv.eventBus());
  auto a_wins = [&] {
    return dv.isInstSequential(dv.findInst("u_ff")) && dv.isInstSequential(dv.findInst("u_ff_clk"));
  };
  enum class Reload { kSuccess, kMissingMin, kSpefLoop };
  for (auto reload : {Reload::kSuccess, Reload::kMissingMin, Reload::kSpefLoop}) {
    check(tv_a.attachFromOpenSta(cfg), "attach sequential OpenSTA view A");
    check(tv_b.attachFromOpenSta(cfg_b), "attach combinational OpenSTA view B");
    const auto mid = dv.findMaster("DFF_SIGCLK");
    check(tv_a.isMasterSequential(mid) && tv_b.masterLibraryName(mid) == "classification_comb" &&
              !tv_b.isMasterSequential(mid), "A and B disagree on DFF_SIGCLK");
    check(a_wins(), "A wins after B attaches");
    if (reload == Reload::kSpefLoop) {
      const auto dir = work_dir / "spef_loop";
      check(fs::create_directory(dir), "create temporary SPEF directory");
      struct RemoveLoop {
        const fs::path& dir;
        ~RemoveLoop() {
          std::error_code ec;
          fs::remove_all(dir, ec);
        }
      } cleanup{dir};
      fs::create_symlink("loop_b", dir / "loop_a");
      fs::create_symlink("loop_a", dir / "loop_b");
      auto loop_cfg = cfg;
      loop_cfg.spef_path = (dir / "loop_a").string();
      bool threw = false;
      try {
        tv_a.attachFromOpenSta(loop_cfg);
      } catch (const fs::filesystem_error&) {
        threw = true;
      }
      check(threw && !tv_a.isAttached(), "SPEF loop throws and detaches A");
      check(!dv.isInstSequential(dv.findInst("u_ff")) && !dv.isInstSequential(dv.findInst("u_ff_clk")),
            "B immediately owns both overrides after the exception");
      check(dv.resyncFromIdb(), "resync after throwing reattachment");
      const auto probe = dv.createInst("u_reload_probe", dv.findMaster("DFF_SIGCLK"), {6000, 1000});
      check(dv.isInstAlive(probe) && !dv.isInstSequential(probe) && dv.destroyInst(probe),
            "B handles instance edits after A throws");
      tv_b.updateIncremental();
      check(!tv_a.isAttached() && tv_b.isAttached(), "only B survives resync and mutation");
    } else if (reload == Reload::kMissingMin) {
      check(!tv_a.loadMinCornerLiberty({(work_dir / "missing_min.lib").string()}) && !tv_a.isAttached(),
            "failed min-corner reload detaches A");
    } else {
      check(tv_a.loadMinCornerLiberty({min_lib.string()}) && tv_a.hasDualCorner(), "load A's min corner");
      ieco::test::checkAsymmetricCorners(dv, tv_a, check);
      check(a_wins(), "A retains priority after min-corner reload");
      check(dv.resyncFromIdb(), "resync conflicting OpenSTA views");
      check(a_wins(), "A retains priority after iDB resync");
      tv_a.detach();
    }
    check(!dv.isInstSequential(dv.findInst("u_ff")) && !dv.isInstSequential(dv.findInst("u_ff_clk")),
          "B takes over after A detaches");
    tv_b.detach();
    ieco::test::checkLefClassification(dv, tv_b, check);
  }
  auto dual_cfg = cfg;
  dual_cfg.min_lib_paths = {min_lib.string()};
  check(tv_a.attachFromOpenSta(dual_cfg), "attach asymmetric OpenSTA corners directly");
  ieco::test::checkAsymmetricCorners(dv, tv_a, check);
  tv_a.detach();
}

void checkMissingCornerMasters(const fs::path& work_dir, ieco::DesignView& dv,
                               ieco::TimingView& tv, ieco::OpenStaAttachConfig cfg) {
  const auto full = cfg.max_lib_paths;
  const auto path = work_dir / "missing_masters.lib";
  auto partial = ieco::test::classificationLib("missing_masters");
  partial.insert(partial.find("DUAL_TS_Z"), "UNUSED_");
  writeText(path, partial);
  auto reject = [&](const std::string& reason) {
    check(!tv.attachFromOpenSta(cfg) && !tv.isAttached(), reason);
    ieco::test::checkLefClassification(dv, tv, check);
  };
  cfg.link_lib_paths = full;
  cfg.max_lib_paths = {path.string()};
  reject("reject live DUAL_TS_Z missing from max Liberty");
  std::swap(cfg.link_lib_paths, cfg.max_lib_paths);
  reject("reject live DUAL_TS_Z missing from explicit link Liberty");
  cfg.max_lib_paths = cfg.link_lib_paths;
  cfg.min_lib_paths = cfg.link_lib_paths;
  reject("reject live DUAL_TS_Z absent from explicit link and both corners");
  cfg.max_lib_paths = full;
  cfg.min_lib_paths.clear();

  auto ordinary = ieco::test::classificationLib("ordinary_buffer");
  const auto macro = ordinary.find("is_macro_cell : true;", ordinary.find("  cell (BUF_MACRO)"));
  ordinary.erase(macro, std::string_view("is_macro_cell : true;").size());
  const auto link = work_dir / "ordinary_buffer.lib";
  writeText(link, ordinary);
  cfg.link_lib_paths = {link.string()};
  reject("reject a link buffer modeled as a macro in max Liberty");

  for (const char* name : {"CORE_MACRO", "ICG_POS", "TBUFX1"}) {
    partial.insert(partial.find(name), "UNUSED_");
  }
  writeText(path, partial);
  cfg.link_lib_paths.clear();
  cfg.max_lib_paths = {path.string()};
  cfg.min_lib_paths = full;
  check(tv.attachFromOpenSta(cfg) && tv.hasDualCorner(), "attach with min-only masters");
  const auto dual = dv.findInst("u_dual_z"), mid = dv.instMaster(dual);
  check(tv.isMasterThreeState(mid) && tv.isPinThreeState(dv.findInstPin(dual, "Z")) &&
            !tv.isPinThreeState(dv.findInstPin(dual, "Y")) && !tv.isPinThreeState(dv.findInstPin(dual, "EN")),
        "min-only DUAL_TS_Z protects only Z");
  check(!tv.isMasterBuffer(mid) && !tv.isMasterInverter(mid) && tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid},
        "min-only master cannot be resized");
  const auto core = dv.findMaster("CORE_MACRO");
  check(tv.isMasterMacro(core) && tv.isMasterSequential(core) && dv.isInstSequential(dv.findInst("u_macro")) &&
            tv.isMasterClockGating(dv.findMaster("ICG_POS")) && !dv.isInstSequential(dv.findInst("u_icg")),
        "min-only macro and clock gate retain sequential overrides");
  check(dv.isDontUseMaster(dv.findMaster("TBUFX1")), "min-only dont_use reaches DesignView");
  tv.detach();
  ieco::test::checkLefClassification(dv, tv, check);
}

void writeSwapFixture(const fs::path& work_dir) {
  std::string lef = kCellLef;
  std::string lib = makeLiberty("swap_lib", 0.70, 25.0, 1.0);
  auto addLef = [&](const std::string& name, std::initializer_list<std::string> pins) {
    std::string cell = "MACRO " + name + "\n  CLASS CORE ; SIZE 1.600 BY 1.000 ; SITE core ;\n";
    int x = 1;
    for (const auto& pin : pins) {
      cell += "  PIN " + pin + " DIRECTION " + (pin == "Q" ? "OUTPUT" : "INPUT") +
              " ; USE " + (pin == "CK" || pin == "G" ? "CLOCK" : "SIGNAL") +
              " ; PORT LAYER M1 ; RECT 0." + std::to_string(x) + " 0.4 0." +
              std::to_string(x + 1) + " 0.6 ; END END " + pin + "\n";
      x += 2;
    }
    lef.insert(lef.rfind("END LIBRARY"), cell + "END " + name + "\n");
  };
  auto table = [](const std::string& name, int ps) {
    return "        " + name + " (scalar) { values (\"" + std::to_string(ps) + "\"); }\n";
  };
  auto arc = [&](const std::string& from, const std::string& type, int delay) {
    std::string text = "      timing () { related_pin : \"" + from + "\"; timing_type : " + type +
                       "; timing_sense : " + (type == "rising_edge" ? "non_unate" : "positive_unate") + ";\n";
    if (type != "clear") text += table("cell_rise", delay) + table("rise_transition", delay / 2);
    return text + table("cell_fall", delay + 2) + table("fall_transition", delay / 2 + 1) + "      }\n";
  };
  auto constraint = [&](const std::string& from, const std::string& type, int ps) {
    std::string text = "      timing () { related_pin : \"" + from + "\"; timing_type : " + type + ";\n";
    text += table("rise_constraint", ps);
    if (type.starts_with("setup") || type.starts_with("hold")) text += table("fall_constraint", ps + 2);
    return text + "      }\n";
  };
  for (bool strong : {false, true}) {
    const std::string suffix = strong ? "_X4" : "_X1";
    const std::string cap = strong ? "0.012" : "0.003";
    addLef("DFFRNQ" + suffix, {"D", "CK", "RN", "Q"});
    addLef("LHQ" + suffix, {"D", "G", "Q"});
    addLef("MAC" + suffix, {"D", "Q"});
    lib.insert(lib.rfind('}'),
        "  cell (DFFRNQ" + suffix + ") {\n"
        "    ff (IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; clear : \"!RN\"; }\n"
        "    pin (CK) { direction : input; clock : true; capacitance : " + cap + "; }\n"
        "    pin (D) { direction : input; capacitance : " + cap + ";\n" +
        constraint("CK", "setup_rising", strong ? 15 : 55) +
        constraint("CK", "hold_rising", strong ? 12 : 32) + "    }\n"
        "    pin (RN) { direction : input; capacitance : " + cap + ";\n" +
        constraint("CK", "recovery_rising", strong ? 20 : 70) +
        constraint("CK", "removal_rising", strong ? 10 : 40) + "    }\n"
        "    pin (Q) { direction : output; function : \"IQ\";\n" +
        arc("CK", "rising_edge", strong ? 30 : 90) + arc("RN", "clear", strong ? 22 : 64) +
        "    }\n  }\n"
        "  cell (LHQ" + suffix + ") {\n"
        "    latch (IQ, IQN) { enable : \"G\"; data_in : \"D\"; }\n"
        "    pin (G) { direction : input; clock : true; capacitance : " + cap + "; }\n"
        "    pin (D) { direction : input; capacitance : " + cap + ";\n" +
        constraint("G", "setup_falling", strong ? 10 : 25) +
        constraint("G", "hold_falling", strong ? 5 : 15) + "    }\n"
        "    pin (Q) { direction : output; function : \"IQ\";\n" +
        arc("G", "rising_edge", strong ? 14 : 36) + arc("D", "combinational", strong ? 12 : 30) +
        "    }\n  }\n"
        "  cell (MAC" + suffix + ") {\n"
        "    is_macro_cell : true;\n"
        "    pin (D) { direction : input; capacitance : " + cap + "; }\n"
        "    pin (Q) { direction : output; function : \"D\";\n" +
        arc("D", "combinational", strong ? 20 : 60) + "    }\n  }\n");
  }
  writeText(work_dir / "swap.lef", lef);
  writeText(work_dir / "swap.lib", lib);

  std::string loads, sinks;
  for (int i = 0; i < 32; ++i) {
    const std::string name = "LOAD" + std::to_string(i);
    loads += "  - " + name + " BUFX1 + PLACED ( " + std::to_string(500 + i * 500) + " 2000 ) N ;\n";
    sinks += " ( " + name + " A )";
  }
  writeText(work_dir / "swap.def", R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN swap_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 0 1000 N DO 100 BY 1 STEP 200 0 ;
ROW ROW_1 core 0 2000 N DO 100 BY 1 STEP 200 0 ;
COMPONENTS 42 ;
  - CLKBUF BUFX1 + PLACED ( 1000 1000 ) N ;
  - DATA BUFX1 + PLACED ( 2000 1000 ) N ;
  - RESET BUFX2 + PLACED ( 3000 1000 ) N ;
  - FF DFFRNQ_X1 + PLACED ( 4000 1000 ) N ;
  - LOGIC BUFX1 + PLACED ( 6000 1000 ) N ;
  - CAP DFFX1 + PLACED ( 7000 1000 ) N ;
  - L LHQ_X1 + PLACED ( 9000 1000 ) N ;
  - M MAC_X1 + PLACED ( 11000 1000 ) N ;
  - ICG ICGX0P5 + PLACED ( 13000 1000 ) N ;
  - GATED DFFX1 + PLACED ( 15000 1000 ) N ;
)DEF" + loads + R"DEF(END COMPONENTS
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 1000 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
  - rst + NET rst + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 3000 ) N ;
END PINS
NETS 13 ;
  - clk ( PIN clk ) ( CLKBUF A ) ( CAP CK ) ( L G ) ( ICG CK ) + USE CLOCK ;
  - launch ( CLKBUF Y ) ( FF CK ) + USE CLOCK ;
  - din ( PIN din ) ( DATA A ) ( L D ) ( ICG E ) ;
  - rst ( PIN rst ) ( RESET A ) ;
  - reset_n ( RESET Y ) ( FF RN ))DEF" + sinks + R"DEF( ;
  - data ( DATA Y ) ( FF D ) ;
  - q ( FF Q ) ( LOGIC A ) ;
  - logic ( LOGIC Y ) ( CAP D ) ;
  - cap_q ( CAP Q ) ;
  - latch_q ( L Q ) ( M D ) ;
  - macro_q ( M Q ) ( GATED D ) ;
  - gated_clk ( ICG ECK ) ( GATED CK ) + USE CLOCK ;
  - gated_q ( GATED Q ) ;
END NETS
END DESIGN
)DEF");
}

void testTrialSyncedTopoSeqAndPausedSync(const fs::path& work_dir) {
  using namespace ieco;
  writeSwapFixture(work_dir);
  const auto sdc = work_dir / "trial_synced_topo.sdc";
  writeText(sdc,
            "create_clock -name core -period 150 [get_ports clk]\n"
            "set_input_delay -clock core 15 [get_ports {din rst}]\n"
            "set_input_transition 20 [get_ports {din rst}]\n");
  OpenStaAttachConfig cfg;
  cfg.max_lib_paths = {(work_dir / "swap.lib").string()};
  cfg.sdc_path = sdc.string();
  cfg.thread_count = 1;

  idb::IdbBuilder builder;
  std::vector<std::string> lefs{(work_dir / "tech.lef").string(), (work_dir / "swap.lef").string()};
  builder.buildLef(lefs);
  builder.buildDef((work_dir / "swap.def").string());

  EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attach(builder.get_def_service()->get_design(), builder.get_def_service()->get_layout()),
        "trial_synced_topo attach design");
  check(tv.attachFromOpenSta(cfg), "trial_synced_topo attach timing");
  tv.updateIncremental();

  const InstId ff = dv.findInst("FF");
  const InstId latch = dv.findInst("L");
  const InstId cap = dv.findInst("CAP");
  const MasterId dff4 = dv.findMaster("DFFRNQ_X4");
  const MasterId lhq4 = dv.findMaster("LHQ_X4");
  check(ff != kInvalidId && latch != kInvalidId && cap != kInvalidId && dff4 != kInvalidId &&
            lhq4 != kInvalidId,
        "trial_synced_topo missing fixture objects");
  const PinId ff_d = dv.findInstPin(ff, "D");
  const PinId ff_q = dv.findInstPin(ff, "Q");
  const PinId cap_d = dv.findInstPin(cap, "D");
  const PinId latch_q = dv.findInstPin(latch, "Q");
  const NetId q_net = dv.pinNet(ff_q);
  const NetId l_net = dv.pinNet(latch_q);

  const float base_cap_slack = tv.pinWorstSlack(cap_d, CornerMode::kLate);
  const float base_latch_arr = tv.pinArrival(latch_q, CornerMode::kLate, RiseFall::kRise);

  auto runReadOnlyQueries = [&](int rounds) {
    float acc = 0.0f;
    for (int r = 0; r < rounds; ++r) {
      for (PinId pid : {ff_d, ff_q, cap_d, latch_q}) {
        acc += tv.pinWorstSlack(pid, CornerMode::kLate);
        acc += tv.pinWorstSlack(pid, CornerMode::kEarly);
        acc += tv.pinSlew(pid, CornerMode::kLate, RiseFall::kRise);
        acc += tv.pinArrival(pid, CornerMode::kLate, RiseFall::kRise);
        acc += tv.pinRequired(pid, CornerMode::kLate, RiseFall::kRise);
      }
      acc += tv.globalMetrics().setup_wns;
    }
    check(std::isfinite(acc), "trial_synced_topo read-only queries produced non-finite value");
  };

  // (a1) 60+ read-only pin queries inside kFullIncremental TrialScope invoke
  //      runIncrementalUpdateImpl 0 extra times after initial eval.
  {
    EcoTransaction tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    TimingView::TrialScope scope(tv, std::span<const InstId>(&ff, 1));
    check(dv.replaceMaster(ff, dff4), "trial_synced_topo replace FF failed");
    const auto tr = scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
    check(tr.valid && tr.actual_accuracy == TrialAccuracy::kFullIncremental,
          "trial_synced_topo kFullIncremental eval failed");
    const float trial_cap_slack = tv.pinWorstSlack(cap_d, CornerMode::kLate);
    check(std::abs(trial_cap_slack - base_cap_slack) > 1e-12f,
          "trial_synced_topo FF swap must change CAP/D slack");
    const uint64_t inc_before = opensta_detail::debugIncrementalUpdateCount();
    const uint64_t arr_before = opensta_detail::debugArrivalUpdateCount();
    runReadOnlyQueries(5);
    check(opensta_detail::debugIncrementalUpdateCount() == inc_before &&
              opensta_detail::debugArrivalUpdateCount() == arr_before,
          "read-only queries in kFullIncremental TrialScope must trigger 0 incremental updates");
    tx.rollback();
  }
  tv.updateIncremental();
  check(std::abs(tv.pinWorstSlack(cap_d, CornerMode::kLate) - base_cap_slack) < 1e-13f,
        "trial_synced_topo (a1) rollback must restore exact baseline");

  // (a2) Local-projection fallback (!used_local_eval, requireds_dirty=true) with saved_rc:
  //      first slack query runs findRequireds ONCE with 0 redundant arrival updates, then
  //      60+ subsequent read-only queries trigger 0 incremental updates.
  {
    EcoTransaction tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    TimingView::TrialScope scope(tv, std::span<const InstId>(&latch, 1));
    check(dv.replaceMaster(latch, lhq4), "trial_synced_topo replace latch failed");
    NetRcTree rc;
    rc.net = l_net;
    rc.node_pins = {latch_q};
    for (PinId pid : dv.netPins(l_net)) {
      if (pid != latch_q && dv.isPinAlive(pid)) {
        rc.segments.push_back({0, static_cast<uint32_t>(rc.node_pins.size()), 400.0, 2e-15});
        rc.node_pins.push_back(pid);
      }
    }
    rc.node_cap_f.assign(rc.node_pins.size(), 1e-15);
    tv.setNetRcTree(rc);
    const auto tr = scope.evaluateTrialDetailed(TrialAccuracy::kLocalProjection);
    check(tr.valid, "trial_synced_topo fallback eval failed");
    const uint64_t inc_before = opensta_detail::debugIncrementalUpdateCount();
    const uint64_t arr_before = opensta_detail::debugArrivalUpdateCount();
    (void)tv.pinWorstSlack(latch_q, CornerMode::kLate);
    const uint64_t inc_after_first = opensta_detail::debugIncrementalUpdateCount();
    const uint64_t arr_after_first = opensta_detail::debugArrivalUpdateCount();
    check(inc_after_first <= inc_before + 1 && arr_after_first == arr_before,
          "requireds materialization after fallback eval must not re-run arrival propagation");
    runReadOnlyQueries(5);
    check(opensta_detail::debugIncrementalUpdateCount() == inc_after_first,
          "subsequent read-only queries in fallback TrialScope must trigger 0 incremental updates");
    tx.rollback();
  }
  tv.updateIncremental();
  check(std::abs(tv.pinArrival(latch_q, CornerMode::kLate, RiseFall::kRise) - base_latch_arr) <
            1e-13f,
        "trial_synced_topo (a2) rollback must restore exact latch arrival");

  // (b1) syncIfTopologyStale() under paused EventBus inside a TrialScope marks timing dirty
  //      so next pin query updates timing ONCE (fresh timing, not stale) and 0 extra times after.
  {
    EcoTransaction tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    TimingView::TrialScope scope(tv, std::span<const InstId>(&ff, 1));
    check(dv.replaceMaster(ff, dff4), "trial_synced_topo (b1) replace FF failed");
    check(tv.netTotalCap(q_net, CornerMode::kLate) > 0.0f,
          "trial_synced_topo (b1) netTotalCap must trigger syncIfTopologyStale");
    const uint64_t inc_before = opensta_detail::debugIncrementalUpdateCount();
    const float trial_slack = tv.pinWorstSlack(cap_d, CornerMode::kLate);
    check(std::abs(trial_slack - base_cap_slack) > 1e-12f,
          "trial_synced_topo (b1) timing must reflect paused-EventBus mutation after netTotalCap");
    const uint64_t inc_after_first = opensta_detail::debugIncrementalUpdateCount();
    check(inc_after_first == inc_before + 1,
          "trial_synced_topo (b1) must run incremental update exactly once");
    runReadOnlyQueries(5);
    check(opensta_detail::debugIncrementalUpdateCount() == inc_after_first,
          "trial_synced_topo (b1) subsequent queries must trigger 0 incremental updates");
    tx.rollback();
  }
  tv.updateIncremental();
  check(std::abs(tv.pinWorstSlack(cap_d, CornerMode::kLate) - base_cap_slack) < 1e-13f,
        "trial_synced_topo (b1) rollback must restore exact baseline");

  // (b2) Top-level syncIfTopologyStale() under paused EventBus must mark requireds dirty so
  //      subsequent slack query sees updated timing and runs 0 extra updates thereafter.
  {
    EcoTransaction tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    check(dv.replaceMaster(ff, dff4), "trial_synced_topo (b2) replace FF failed");
    check(tv.netTotalCap(q_net, CornerMode::kLate) > 0.0f,
          "trial_synced_topo (b2) top-level netTotalCap failed");
    const float mutated_slack = tv.pinWorstSlack(cap_d, CornerMode::kLate);
    check(std::abs(mutated_slack - base_cap_slack) > 1e-12f,
          "trial_synced_topo (b2) top-level paused mutation must update slack after netTotalCap");
    const uint64_t inc_after = opensta_detail::debugIncrementalUpdateCount();
    runReadOnlyQueries(5);
    check(opensta_detail::debugIncrementalUpdateCount() == inc_after,
          "trial_synced_topo (b2) subsequent top-level queries must trigger 0 incremental updates");
    tx.rollback();
  }
  tv.updateIncremental();
  check(std::abs(tv.pinWorstSlack(cap_d, CornerMode::kLate) - base_cap_slack) < 1e-13f,
        "trial_synced_topo (b2) rollback must restore exact baseline");

  // (c) Nested TrialScope rollback & nested commit restore pre-trial timing cleanly.
  {
    EcoTransaction outer_tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    TimingView::TrialScope outer_scope(tv, std::span<const InstId>(&ff, 1));
    check(dv.replaceMaster(ff, dff4), "nested outer replace FF failed");
    const auto outer_tr = outer_scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
    check(outer_tr.valid, "nested outer eval failed");
    const float outer_cap_slack = tv.pinWorstSlack(cap_d, CornerMode::kLate);
    check(std::abs(outer_cap_slack - base_cap_slack) > 1e-12f,
          "nested outer must change CAP/D slack");
    const uint64_t outer_inc = opensta_detail::debugIncrementalUpdateCount();
    runReadOnlyQueries(5);
    check(opensta_detail::debugIncrementalUpdateCount() == outer_inc,
          "nested outer read-only queries must trigger 0 incremental updates");

    float inner_latch_arr = 0.0f;
    {
      EcoTransaction inner_tx(dv);
      TimingView::TrialScope inner_scope(tv, std::span<const InstId>(&latch, 1));
      check(dv.replaceMaster(latch, lhq4), "nested inner replace latch failed");
      const auto inner_tr = inner_scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
      check(inner_tr.valid, "nested inner eval failed");
      inner_latch_arr = tv.pinArrival(latch_q, CornerMode::kLate, RiseFall::kRise);
      check(std::abs(inner_latch_arr - base_latch_arr) > 1e-12f,
            "nested inner must change latch arrival");
      const uint64_t inner_inc = opensta_detail::debugIncrementalUpdateCount();
      runReadOnlyQueries(5);
      check(opensta_detail::debugIncrementalUpdateCount() == inner_inc,
            "nested inner read-only queries must trigger 0 incremental updates");
      inner_tx.rollback();
    }
    check(std::abs(tv.pinWorstSlack(cap_d, CornerMode::kLate) - outer_cap_slack) < 1e-13f &&
              std::abs(tv.pinArrival(latch_q, CornerMode::kLate, RiseFall::kRise) -
                       base_latch_arr) < 1e-13f,
          "nested inner rollback must preserve outer edit and restore inner latch timing");
    const uint64_t post_inner_rb_inc = opensta_detail::debugIncrementalUpdateCount();
    runReadOnlyQueries(5);
    check(opensta_detail::debugIncrementalUpdateCount() == post_inner_rb_inc,
          "post-inner-rollback outer read-only queries must trigger 0 incremental updates");

    {
      EcoTransaction inner_tx2(dv);
      TimingView::TrialScope inner_scope2(tv, std::span<const InstId>(&latch, 1));
      check(dv.replaceMaster(latch, lhq4), "nested inner commit replace latch failed");
      inner_tx2.commit();
      inner_scope2.commit();
    }
    check(std::abs(tv.pinArrival(latch_q, CornerMode::kLate, RiseFall::kRise) - inner_latch_arr) <
              1e-13f,
          "nested inner commit must remain visible in outer TrialScope");
    outer_tx.rollback();
  }
  tv.updateIncremental();
  check(std::abs(tv.pinWorstSlack(cap_d, CornerMode::kLate) - base_cap_slack) < 1e-13f &&
            std::abs(tv.pinArrival(latch_q, CornerMode::kLate, RiseFall::kRise) - base_latch_arr) <
                1e-13f,
        "nested outer rollback must restore exact pre-trial baseline");

  // (d) Nested TrialScope opened after outer kLocalProjection fast-equiv swap under paused
  //     EventBus must flush parent timing before child reads endpoint slack / globalMetricsDetailed.
  {
    EcoTransaction outer_tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    TimingView::TrialScope outer_scope(tv, std::span<const InstId>(&ff, 1));
    check(dv.replaceMaster(ff, dff4), "nested local outer replace FF failed");
    const auto outer_loc = outer_scope.evaluateTrialDetailed(TrialAccuracy::kLocalProjection);
    check(outer_loc.valid && outer_loc.actual_accuracy == TrialAccuracy::kLocalProjection,
          "nested local outer must use kLocalProjection");
    const float local_cap_slack = tv.pinWorstSlack(cap_d, CornerMode::kLate);
    check(std::abs(local_cap_slack - base_cap_slack) > 1e-12f,
          "nested local outer must change CAP/D slack");
    {
      TimingView::TrialScope inner_scope(tv, std::span<const InstId>(&latch, 1));
      const float child_ep_slack = tv.endpointWorstSlack(cap_d, CornerMode::kLate);
      check(std::abs(child_ep_slack - local_cap_slack) < 1e-12f,
            "child TrialScope after outer kLocalProjection must see parent swap, not stale baseline");
    }
    outer_tx.rollback();
  }
  tv.updateIncremental();
  check(std::abs(tv.pinWorstSlack(cap_d, CornerMode::kLate) - base_cap_slack) < 1e-13f,
        "trial_synced_topo (d) rollback must restore exact baseline");

  // (e) Canceled inner swap+rollback + uncommitted RC + netTotalCap inside open outer tx
  //     must NOT implicitly commit speculative RC when the outer TrialScope ends.
  {
    const float base_q_elm = tv.elmoreDelay(dv.findInstPin(dv.findInst("LOGIC"), "A"),
                                            CornerMode::kLate, RiseFall::kRise);
    EcoTransaction outer_tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    {
      TimingView::TrialScope outer_scope(tv, std::span<const InstId>(&ff, 1));
      {
        EcoTransaction canceled_tx(dv);
        check(dv.replaceMaster(ff, dff4), "canceled inner swap failed");
        canceled_tx.rollback();
      }
      NetRcTree spec_rc;
      spec_rc.net = q_net;
      spec_rc.node_pins = {ff_q, dv.findInstPin(dv.findInst("LOGIC"), "A")};
      spec_rc.node_cap_f = {20e-15, 20e-15};
      spec_rc.segments = {{0, 1, 2000.0, 25e-15}};
      tv.setNetRcTree(spec_rc);
      check(tv.netTotalCap(q_net, CornerMode::kLate) > 0.0f,
            "canceled swap netTotalCap failed");
      // outer_scope ends uncommitted while outer_tx is still active -> must roll back spec_rc!
    }
    tv.updateIncremental();
    const float after_elm = tv.elmoreDelay(dv.findInstPin(dv.findInst("LOGIC"), "A"),
                                           CornerMode::kLate, RiseFall::kRise);
    check(std::abs(after_elm - base_q_elm) < 1e-14f,
          "canceled inner swap must not cause outer TrialScope to implicitly commit speculative RC");
    outer_tx.rollback();
  }

  // (f) Paused-EventBus downsize + syncIfTopologyStale() (netTotalCap) must preserve DRV refresh
  //     seeds so subsequent globalMetricsDetailed() sees the new cap/slew violations!
  {
    const InstId rst_drv = dv.findInst("RESET");
    const NetId rst_net = dv.findNet("reset_n");
    const MasterId bufx1 = dv.findMaster("BUFX1");
    check(rst_drv != kInvalidId && rst_net != kInvalidId && bufx1 != kInvalidId,
          "trial_synced_topo (f) missing RESET/reset_n/BUFX1");
    const auto base_m = tv.globalMetricsDetailed();
    const uint32_t base_drv = base_m.metrics.slew_violations + base_m.metrics.cap_violations;
    EcoTransaction tx(dv);
    ScopedCallbackPause pause(session.eventBus());
    TimingView::TrialScope scope(tv, std::span<const InstId>(&rst_drv, 1));
    check(dv.replaceMaster(rst_drv, bufx1), "trial_synced_topo (f) downsize RESET failed");
    check(tv.netTotalCap(rst_net, CornerMode::kLate) > 0.0f,
          "trial_synced_topo (f) netTotalCap failed");
    const auto trial_m = tv.globalMetricsDetailed();
    const uint32_t trial_drv = trial_m.metrics.slew_violations + trial_m.metrics.cap_violations;
    check(trial_m.valid && trial_m.complete_drv && trial_drv > base_drv,
          "paused syncIfTopologyStale() must preserve DRV refresh coverage (base=" +
              std::to_string(base_drv) + ", trial=" + std::to_string(trial_drv) + ")");
    tx.rollback();
  }
  tv.updateIncremental();

  session.flushAllAndDetach();
  std::cout << "[TrialSyncedTopoSeq] read-only query, paused syncIfTopologyStale & nested "
               "TrialScope tests PASSED\n";
}

void testSequentialFastEquivSwap(const fs::path& work_dir) {
  using namespace ieco;
  writeSwapFixture(work_dir);
  const auto sdc = work_dir / "swap.sdc";
  OpenStaAttachConfig cfg;
  cfg.max_lib_paths = {(work_dir / "swap.lib").string()};
  cfg.sdc_path = sdc.string();
  cfg.thread_count = 1;

  struct Fixture {
    idb::IdbBuilder builder;
    EcoSession session;
  };
  auto attach = [&](Fixture& fixture, const std::string& inst, const std::string& master) {
    auto& builder = fixture.builder;
    std::vector<std::string> lefs{(work_dir / "tech.lef").string(), (work_dir / "swap.lef").string()};
    builder.buildLef(lefs);
    builder.buildDef((work_dir / "swap.def").string());
    auto& dv = fixture.session.design();
    auto& tv = fixture.session.timing();
    check(dv.attach(builder.get_def_service()->get_design(), builder.get_def_service()->get_layout()),
          "attach swap design");
    if (!master.empty()) {
      check(dv.replaceMaster(dv.findInst(inst), dv.findMaster(master)), "prepare independent " + master);
    }
    check(tv.attachFromOpenSta(cfg), "attach swap timing");
    NetRcTree reset;
    reset.net = dv.findNet("reset_n");
    reset.node_pins = {dv.netDriverPin(reset.net)};
    for (PinId pid : dv.netPins(reset.net)) {
      if (pid == reset.node_pins.front()) continue;
      reset.segments.push_back({0, static_cast<uint32_t>(reset.node_pins.size()), 500.0, 0.0});
      reset.node_pins.push_back(pid);
    }
    check(reset.segments.size() == 33, "reset fanout must exceed the local reduction cutoff");
    reset.node_cap_f.assign(reset.node_pins.size(), 1e-15);
    tv.setNetRcTree(reset);
    NetRcTree clk_rc;
    clk_rc.net = dv.findNet("launch");
    clk_rc.node_pins = {dv.netDriverPin(clk_rc.net)};
    for (PinId pid : dv.netPins(clk_rc.net)) {
      if (pid == clk_rc.node_pins.front()) continue;
      clk_rc.segments.push_back({0, static_cast<uint32_t>(clk_rc.node_pins.size()), 350.0, 0.0});
      clk_rc.node_pins.push_back(pid);
    }
    clk_rc.node_cap_f.assign(clk_rc.node_pins.size(), 1e-15);
    tv.setNetRcTree(clk_rc);
    tv.updateIncremental();
  };

  const auto late = CornerMode::kLate, early = CornerMode::kEarly;
  const auto rise = RiseFall::kRise;
  auto pin = [](EcoSession& session, const char* name, const char* port) {
    auto& dv = session.design();
    auto pid = dv.findInstPin(dv.findInst(name), port);
    check(dv.isPinAlive(pid), std::string("missing swap pin ") + name + "/" + port);
    return pid;
  };
  auto timings = [&](EcoSession& session) {
    auto& tv = session.timing();
    std::map<std::string, float> values;
    for (const auto& [name, port] : {std::pair{"FF", "D"}, {"FF", "RN"}, {"FF", "Q"}, {"CAP", "D"},
                                     {"L", "D"}, {"L", "Q"}, {"M", "Q"}, {"ICG", "ECK"}, {"GATED", "D"}}) {
      const auto pid = pin(session, name, port);
      for (auto mode : {late, early}) {
        for (auto rf : {rise, RiseFall::kFall}) {
          const std::string key = std::string(name) + "/" + port + (mode == late ? " late" : " early") +
                                  (rf == rise ? " rise " : " fall ");
          values[key + "arrival"] = tv.pinArrival(pid, mode, rf);
          values[key + "required"] = tv.pinRequired(pid, mode, rf);
          values[key + "slew"] = tv.pinSlew(pid, mode, rf);
          values[key + "slack"] = tv.pinSlack(pid, mode, rf);
        }
      }
    }
    values["reset Elmore"] = tv.elmoreDelay(pin(session, "FF", "RN"), late, rise);
    values["clk Elmore"] = tv.elmoreDelay(pin(session, "FF", "CK"), late, rise);
    return values;
  };
  auto compare = [&](EcoSession& session, const auto& expected, const std::string& label) {
    const auto actual = timings(session);
    for (const auto& [key, wanted] : expected) {
      const float value = actual.at(key);
      check(value == wanted, label + " " + key + " in ps: " +
            std::to_string(value * 1e12f) + " vs " + std::to_string(wanted * 1e12f));
    }
  };
  auto metrics = [](TimingView& tv) {
    const auto r = tv.globalMetricsDetailed();
    check(r.valid && r.complete_requireds && r.complete_drv &&
              r.actual_accuracy == TrialAccuracy::kFullIncremental, "complete swap baseline");
    const auto& m = r.metrics;
    return std::tuple{m.setup_wns, m.setup_tns, m.hold_wns, m.hold_tns, m.slew_violations,
                      m.cap_violations, m.fanout_violations, r.raw_setup_wns, r.raw_hold_wns,
                      r.raw_reg2reg_setup_wns, r.raw_reg2reg_setup_tns, r.raw_reg2icg_setup_wns,
                      r.raw_reg2icg_setup_tns, r.measured_setup_endpoints, r.measured_hold_endpoints};
  };

  auto exercise = [&](const std::string& name, const std::string& target, bool propagated) {
    const std::string label = target + (propagated ? " propagated" : " ideal");
    writeText(sdc, "create_clock -name core -period 150 [get_ports clk]\n"
                   "set_input_delay -clock core 15 [get_ports {din rst}]\n"
                   "set_input_transition 20 [get_ports {din rst}]\n" +
                   std::string(propagated ? "set_propagated_clock [all_clocks]\n" : ""));
    Fixture current, reference;
    attach(current, name, "");
    attach(reference, name, target);
    auto& session = current.session;
    auto& dv = session.design();
    auto& tv = session.timing();
    auto& ref = reference.session.timing();
    const auto iid = dv.findInst(name);
    const auto orig = dv.instMaster(iid), next = dv.findMaster(target);
    const auto baseline_metrics = metrics(tv);
    const auto baseline = timings(session);
    const auto expected = timings(reference.session);
    check(baseline != expected, label + " must change timing");
    const bool ff = name == "FF";
    for (auto mid : {orig, next}) {
      if (ff || name == "L") check(tv.isMasterSequential(mid), label + " sequential");
      if (name == "M") check(tv.isMasterMacro(mid), label + " macro");
      if (name == "ICG") check(tv.isMasterClockGating(mid), label + " clock gate");
    }
    const auto d = pin(session, "FF", "D"), rn = pin(session, "FF", "RN"), q = pin(session, "FF", "Q");
    if (ff) {
      check(expected.at("reset Elmore") > baseline.at("reset Elmore") && baseline.at("reset Elmore") > 0,
            label + " reset load changes Elmore");
      for (auto pid : {d, rn, q, pin(session, "CAP", "D")}) {
        for (auto mode : {late, early}) {
          check(std::isfinite(tv.pinSlack(pid, mode, rise)), label + " unconstrained FF path");
        }
      }
    }

    // Evaluate once per scope so the first evaluation's graph snapshot can be restored.
    for (int i = 0; i < (ff ? 2 : 1); ++i) {
      {
        EcoTransaction tx(dv);
        TimingView::TrialScope trial(tv, {&iid, 1});
        check(dv.replaceMaster(iid, next), label + " trial swap");
        const auto result = trial.evaluateTrialDetailed(TrialAccuracy::kLocalProjection);
        check(result.valid, label + " trial timing");
        if (ff) {
          check(result.actual_accuracy == TrialAccuracy::kLocalProjection, label + " fell back to full STA");
          for (auto mode : {late, early}) {
            // The projection keeps the launch clock and high-fanout reset driver
            // frozen. RN slack changes by the recovery/removal margin alone.
            const std::string edge = mode == late ? " late rise " : " early rise ";
            const float gain = mode == late ? 50e-12f : 30e-12f;
            const float old_slack = baseline.at("FF/RN" + edge + "slack");
            check(std::abs(tv.pinSlack(rn, mode, rise) - old_slack - gain) < 1e-15f,
                  label + " local recovery/removal");
            check(std::abs(tv.pinArrival(q, mode, rise) - baseline.at("FF/Q" + edge + "arrival") +
                           60e-12f) < 1e-15f, label + " local CK-to-Q delay");
            const float data_gain = tv.pinSlack(d, mode, rise) - baseline.at("FF/D" + edge + "slack");
            const float q_gain = tv.pinSlack(q, mode, rise) - baseline.at("FF/Q" + edge + "slack");
            check(data_gain > 20e-12f && (mode == late ? q_gain : -q_gain) > 50e-12f,
                  label + " projected D and Q slack");
            if (!propagated) {
              // Projection stops after LOGIC, freezing the downstream capture check slew.
              check(std::abs(tv.pinSlack(d, mode, rise) - expected.at("FF/D" + edge + "slack")) < 1e-15f &&
                        std::abs(tv.pinSlack(q, mode, rise) - expected.at("FF/Q" + edge + "slack")) < 1e-12f,
                    label + " local D and Q slack vs reference");
            }
          }
        }
        tx.rollback();
      }
      check(dv.instMaster(iid) == orig, label + " rollback master");
      if (!ff) tv.updateIncremental();
      const auto restored = metrics(tv);
      compare(session, baseline, label + " rollback");
      check(restored == baseline_metrics, label + " rollback metrics");
    }
    if (ff && !propagated) {
      check(expected.at("clk Elmore") > baseline.at("clk Elmore") && baseline.at("clk Elmore") > 0,
            label + " ideal clock load changes Elmore");
      auto compareFinite = [&](const auto& wanted_map, const std::string& tag) {
        const auto actual = timings(session);
        for (const auto& [key, wanted] : wanted_map) {
          if (!std::isfinite(wanted)) continue;
          const float value = actual.at(key);
          check(value == wanted, tag + " " + key + " in ps: " +
                std::to_string(value * 1e12f) + " vs " + std::to_string(wanted * 1e12f));
        }
      };
      // Direct authoritative timing query inside an active trial before evaluateTrial()
      // must flush deferred fast-swap invalidations and restore cleanly on rollback.
      {
        EcoTransaction direct_tx(dv);
        TimingView::TrialScope direct_scope(tv, {&iid, 1});
        check(dv.replaceMaster(iid, next), "direct query FF swap");
        tv.updateIncremental();
        compareFinite(expected, "direct query before evaluateTrial");
        direct_tx.rollback();
      }
      compareFinite(baseline, "direct query rollback");
      check(metrics(tv) == baseline_metrics, "direct query rollback metrics");

      // Outer FF local evaluation followed by a child trial scope (which runs
      // authoritative timing at child entry) must NOT reuse a stale parent fast rollback.
      {
        EcoTransaction parent_tx(dv);
        TimingView::TrialScope parent(tv, {&iid, 1});
        check(dv.replaceMaster(iid, next), "parent local FF swap");
        const auto parent_res = parent.evaluateTrialDetailed(TrialAccuracy::kLocalProjection);
        check(parent_res.valid && parent_res.actual_accuracy == TrialAccuracy::kLocalProjection,
              "parent local FF evaluation");
        {
          const auto logic = dv.findInst("LOGIC");
          EcoTransaction child_tx(dv);
          TimingView::TrialScope child(tv, {&logic, 1});
          check(dv.replaceMaster(logic, dv.findMaster("BUFX2")), "child buffer swap after parent FF");
          check(child.evaluateTrialDetailed().valid, "child evaluation after parent FF");
          child_tx.rollback();
        }
        parent_tx.rollback();
      }
      compareFinite(baseline, "parent local + child scope rollback");
      check(metrics(tv) == baseline_metrics, "parent local + child scope rollback metrics");

      // Parent FF swap + pre-child pinInputCap() (syncs fast swap) -> empty child scope
      // (authoritative timing) -> child rollback -> parent first evaluation -> parent rollback
      // must fall back to full incremental and never reuse X4 delays as baseline.
      {
        EcoTransaction parent_tx(dv);
        TimingView::TrialScope parent(tv, {&iid, 1});
        check(dv.replaceMaster(iid, next), "parent pre-child FF swap");
        check(tv.pinInputCap(d) > 0.0f, "sync pre-child fast swap via pinInputCap");
        {
          EcoTransaction child_tx(dv);
          TimingView::TrialScope child(tv, {&iid, 1});
          child_tx.rollback();
        }
        const auto post_child = parent.evaluateTrialDetailed(TrialAccuracy::kLocalProjection);
        check(post_child.valid && post_child.actual_accuracy == TrialAccuracy::kFullIncremental,
              "parent post-child evaluation must require full incremental");
        parent_tx.rollback();
      }
      compareFinite(baseline, "parent post-child eval rollback");
      check(metrics(tv) == baseline_metrics, "parent post-child eval rollback metrics");

      // A second evaluation forces general child rollback. The outer buffer
      // rollback must not replay the child's X4 master on the restored FF.
      const auto logic = dv.findInst("LOGIC");
      {
        EcoTransaction outer_tx(dv);
        TimingView::TrialScope outer(tv, {&logic, 1});
        {
          EcoTransaction child_tx(dv);
          TimingView::TrialScope child(tv, {&iid, 1});
          check(dv.replaceMaster(iid, next), "nested FF swap");
          (void)child.evaluateTrial();
          const auto result = child.evaluateTrialDetailed();
          check(result.valid && result.actual_accuracy == TrialAccuracy::kLocalProjection, "nested FF reevaluation");
          child_tx.rollback();
        }
        check(dv.replaceMaster(logic, dv.findMaster("BUFX2")), "parent buffer swap");
        check(outer.evaluateTrialDetailed().valid, "parent evaluation after child rollback");
        outer_tx.rollback();
      }
      tv.updateIncremental();
      compare(session, baseline, "nested rollback");
      check(metrics(tv) == baseline_metrics, "nested rollback metrics");
    }
    {
      EcoTransaction tx(dv);
      TimingView::TrialScope trial(tv, {&iid, 1});
      check(dv.replaceMaster(iid, next), label + " winning swap");
      (void)trial.evaluateTrial();
      if (ff) check(tv.globalMetricsDetailed().actual_accuracy == TrialAccuracy::kLocalProjection,
                    label + " winning trial fell back to full STA");
      tx.commit();
    }
    tv.updateIncremental();
    compare(session, expected, label + " commit");
    check(metrics(tv) == metrics(ref), label + " committed global metrics");
  };
  exercise("FF", "DFFRNQ_X4", false);
  exercise("FF", "DFFRNQ_X4", true);
  exercise("L", "LHQ_X4", true);
  exercise("M", "MAC_X4", true);
  exercise("ICG", "ICGX4", true);
}

void testTransparentLatchLoopAndBorrowClassification(const fs::path& work_dir) {
  const auto cells = work_dir / "latch.lef";
  const auto lib = work_dir / "latch.lib";
  const auto def = work_dir / "latch.def";
  const auto sdc = work_dir / "latch.sdc";
  std::string lef = kCellLef;
  lef.insert(lef.rfind("END LIBRARY"), R"LEF(
MACRO LATCHX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.600 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END D
  PIN G DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.40 0.4 0.50 0.6 ; END END G
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.40 0.4 1.50 0.6 ; END END Q
END LATCHX1
)LEF");
  writeText(cells, lef);
  std::string liberty = makeLiberty("latch_lib", 0.70, 25.0, 1.0);
  liberty.insert(liberty.rfind('}'), R"LIB(
  cell (LATCHX1) {
    area : 1.60;
    latch (IQ, IQN) { enable : "G"; data_in : "D"; }
    pin (G) { direction : input; clock : true; capacitance : 0.006; }
    pin (D) {
      direction : input; capacitance : 0.004;
      timing () { related_pin : "G"; timing_type : setup_falling;
        rise_constraint (scalar) { values ("10"); }
        fall_constraint (scalar) { values ("10"); }
      }
      timing () { related_pin : "G"; timing_type : hold_falling;
        rise_constraint (scalar) { values ("5"); }
        fall_constraint (scalar) { values ("5"); }
      }
    }
    pin (Q) {
      direction : output; function : "IQ";
      timing () { related_pin : "G"; timing_type : rising_edge;
        cell_rise (scalar) { values ("10"); }
        cell_fall (scalar) { values ("10"); }
        rise_transition (scalar) { values ("20"); }
        fall_transition (scalar) { values ("20"); }
      }
      timing () { related_pin : "D"; timing_type : combinational; timing_sense : positive_unate;
        cell_rise (scalar) { values ("15"); }
        cell_fall (scalar) { values ("15"); }
        rise_transition (scalar) { values ("20"); }
        fall_transition (scalar) { values ("20"); }
      }
    }
  }
)LIB");
  writeText(lib, liberty);
  writeText(def, R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN latch_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 1000 1000 N DO 80 BY 1 STEP 200 0 ;
COMPONENTS 5 ;
  - L LATCHX1 + PLACED ( 2000 1000 ) N ;
  - U_FB BUFX1 + PLACED ( 4000 1000 ) N ;
  - FF_FB DFFX1 + PLACED ( 6000 1000 ) N ;
  - L_IN LATCHX1 + PLACED ( 8000 1000 ) N ;
  - FF_IN DFFX1 + PLACED ( 10000 1000 ) N ;
END COMPONENTS
PINS 2 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 1000 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
END PINS
NETS 7 ;
  - clk ( PIN clk ) ( L G ) ( L_IN G ) ( FF_FB CK ) ( FF_IN CK ) + USE CLOCK ;
  - feedback ( L Q ) ( U_FB A ) ( FF_FB D ) ;
  - loop ( U_FB Y ) ( L D ) ;
  - din ( PIN din ) ( L_IN D ) ;
  - data ( L_IN Q ) ( FF_IN D ) ;
  - q_fb ( FF_FB Q ) ;
  - q_in ( FF_IN Q ) ;
END NETS
END DESIGN
)DEF");
  idb::IdbBuilder builder;
  std::vector<std::string> lefs{(work_dir / "tech.lef").string(), cells.string()};
  builder.buildLef(lefs);
  builder.buildDef(def.string());
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attach(builder.get_def_service()->get_design(), builder.get_def_service()->get_layout()),
        "latch fixture design attachment");
  ieco::OpenStaAttachConfig cfg;
  cfg.max_lib_paths = {lib.string()};
  cfg.sdc_path = sdc.string();
  cfg.thread_count = 1;

  const auto late = ieco::CornerMode::kLate;
  const auto loop_d = dv.findInstPin(dv.findInst("L"), "D");
  const auto loop_q = dv.findInstPin(dv.findInst("L"), "Q");
  const auto fb_d = dv.findInstPin(dv.findInst("FF_FB"), "D");
  const auto input_d = dv.findInstPin(dv.findInst("L_IN"), "D");
  const auto input_q = dv.findInstPin(dv.findInst("L_IN"), "Q");
  const auto ff_d = dv.findInstPin(dv.findInst("FF_IN"), "D");
  const auto din = dv.netDriverPin(dv.findNet("din"));
  for (bool open : {false, true}) {
    std::string constraints = R"SDC(
create_clock -name clk -period 100 [get_ports clk]
set_input_delay -clock clk 22 [get_ports din]
)SDC";
    if (open) {
      // The open loop has no clock launch. A reference pin schedules the seed
      // at L/D, and zero loop delay lets arrivals converge with cyclic prevPaths.
      constraints += R"SDC(
set_case_analysis 1 [get_pins {L/G L_IN/G}]
set_assigned_delay -cell -from [get_pins L/D] -to [get_pins L/Q] 0
set_assigned_delay -cell -from [get_pins U_FB/A] -to [get_pins U_FB/Y] 0
set_input_delay -clock clk -reference_pin [get_pins FF_IN/CK] 30 [get_pins L/D]
)SDC";
    }
    writeText(sdc, constraints);
    check(tv.attachFromOpenSta(cfg), "latch fixture timing attachment");
    const auto t0 = std::chrono::steady_clock::now();
    tv.updateIncremental();
    const auto details = tv.globalMetricsDetailed();
    const auto groups = tv.groupMetrics();
    const auto feedback_endpoint = open ? fb_d : loop_d;
    const auto slack = tv.endpointWorstSlack(feedback_endpoint, late);
    const auto tagged = tv.collectTaggedChecks({}, /*include_all_endpoints=*/true);
    const auto ends = tv.findPathEnds(late, 8);
    const auto paths = tv.findSetupDataPaths(8, /*include_non_violating=*/true);
    check(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500),
          "transparent latch timing queries took too long");

    check(details.valid && groups.valid && tagged.complete, "incomplete latch timing results");
    check(groups.reg2reg.measured_setup_endpoints == (open ? 1u : 3u) &&
              groups.io.measured_setup_endpoints == 1u,
          "latch endpoint counts must distinguish register and input launches");
    check(std::isfinite(slack) && std::abs(slack - details.raw_reg2reg_setup_wns) < 1e-13f,
          "feedback endpoint slack must determine the reg2reg WNS");

    auto checkGroup = [&](ieco::PinId pin, std::string_view prefix) {
      bool found = false;
      for (const auto& tc : tagged.entries) {
        if (tc.pin != pin || tc.corner != late || tc.coverage != ieco::CheckCoverage::kFinite) continue;
        check(tc.group.starts_with(prefix), "wrong latch timing group at pin " +
                  std::to_string(pin) + ": " + tc.group);
        found = true;
      }
      check(found, "missing latch timing check at pin " + std::to_string(pin));
    };
    auto endpoint = [&](ieco::PinId pin) -> const ieco::PathEndSummary& {
      const auto it = std::ranges::find(ends, pin, &ieco::PathEndSummary::endpoint_pin);
      check(it != ends.end(), "missing latch path endpoint " + std::to_string(pin));
      return *it;
    };

    checkGroup(fb_d, "reg2reg:");
    checkGroup(ff_d, open ? "in2reg:" : "reg2reg:");
    check(std::abs(endpoint(ff_d).arrival_s - 37e-12f) < 1e-13f,
          "22 ps input plus 15 ps D->Q must reach FF_IN/D");
    if (open) {
      check(endpoint(ff_d).path_pins == std::vector<ieco::PinId>{din, input_d, input_q, ff_d},
            "constant-open latch must retain the full input path");
      check(endpoint(fb_d).path_pins.empty() && std::abs(endpoint(fb_d).arrival_s - 30e-12f) < 1e-13f,
            "constant-open loop must retain endpoint timing without inventing a launch pin");
    } else {
      checkGroup(loop_d, "reg2reg:");
      checkGroup(input_d, "in2reg:");
      check(endpoint(input_d).path_pins == std::vector<ieco::PinId>{din, input_d} &&
                endpoint(ff_d).path_pins == std::vector<ieco::PinId>{input_q, ff_d},
            "borrowing latch must split the input and register paths at D and Q");
      // The feedback delay exceeds the transparent window. Borrowing saturates
      // at 50 ps - 10 ps setup, so Q arrives at 40 + 15 ps instead of G->Q's 10 ps.
      check(slack < 0 && std::abs(endpoint(fb_d).arrival_s - 55e-12f) < 1e-13f &&
                endpoint(loop_d).path_pins == std::vector<ieco::PinId>{
                    loop_q, dv.findInstPin(dv.findInst("U_FB"), "A"),
                    dv.findInstPin(dv.findInst("U_FB"), "Y"), loop_d},
            "clocked feedback must borrow through D->Q and expand from L/Q");
    }

    check(paths.size() == (open ? 1u : 2u), "only setup paths with a launch pin can be expanded");
    auto checkSetupPath = [&](ieco::PinId launch, ieco::PinId capture) {
      const auto it = std::ranges::find(paths, capture, &ieco::SetupDataPath::capture_data_pin);
      check(it != paths.end() && it->launch_data_pin == launch,
            "missing or incorrect latch setup path to pin " + std::to_string(capture));
    };
    checkSetupPath(open ? din : input_q, ff_d);
    if (!open) checkSetupPath(loop_q, fb_d);
    tv.detach();
  }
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
  idb::IdbBuilder builder;
  std::vector<std::string> lefs{(work_dir / "tech.lef").string(), cells.string()};
  builder.buildLef(lefs);
  builder.buildDef(def.string());
  ieco::EcoSession session;
  auto& dv = session.design();
  auto& tv = session.timing();
  check(dv.attach(builder.get_def_service()->get_design(), builder.get_def_service()->get_layout()),
        "classification design attachment");
  ieco::test::checkLefClassification(dv, tv, check);
  ieco::OpenStaAttachConfig cfg;
  cfg.max_lib_paths = {lib.string()};
  cfg.sdc_path = (work_dir / "missing_classification.sdc").string();
  check(!tv.attachFromOpenSta(cfg) && !tv.isAttached(), "missing SDC must fail OpenSTA attachment");
  ieco::test::checkLefClassification(dv, tv, check);
  check(!dv.isDontUseMaster(dv.findMaster("TBUFX1")), "failed attachment must not publish dont_use");

  cfg.sdc_path = sdc.string();
  checkMissingCornerMasters(work_dir, dv, tv, cfg);
  check(tv.attachFromOpenSta(cfg), "classification OpenSTA attachment");
  ieco::test::checkLibertyClassification(dv, tv, check);
  ieco::test::checkMixedTimingRegister(dv, tv, check);
  {
    ieco::TimingView secondary_tv(dv, session.eventBus());
    // An initial SPEF failure runs detach() after OpenSTA marks itself attached.
    auto bad_cfg = cfg;
    bad_cfg.spef_path = (work_dir / "missing_classification.spef").string();
    check(!secondary_tv.attachFromOpenSta(bad_cfg) && !secondary_tv.isAttached(), "missing secondary SPEF");
    ieco::test::checkLibertyClassification(dv, tv, check);
    check(secondary_tv.attachFromOpenSta(cfg), "secondary OpenSTA attachment");
    ieco::test::checkLibertyClassification(dv, tv, check);
    ieco::test::checkLibertyClassification(dv, secondary_tv, check);
  }
  ieco::test::checkSurvivingTimingView(dv, tv, check);
  tv.detach();
  ieco::test::checkLefClassification(dv, tv, check);

  checkSequentialOutputFunctions(work_dir, dv, tv, cfg);
  checkSequentialOverrideReload(work_dir, dv, tv, cfg);
  check(tv.attachFromOpenSta(cfg), "reattach OpenSTA for classification edits");
  ieco::test::checkResizeEquivalence(dv, tv, check);
  ieco::test::checkResizeEndpoints(dv, tv, check);
  check(dv.isDontUseMaster(dv.findMaster("TBUFX1")), "Liberty dont_use after attachment");
  check(dv.resyncFromIdb(), "classification iDB resync");
  ieco::test::checkLibertyClassification(dv, tv, check);
  check(dv.isDontUseMaster(dv.findMaster("TBUFX1")), "Liberty dont_use after iDB resync");
  ieco::test::checkClassificationEdits(dv, tv, check);

  const auto partial_lib = work_dir / "partial.lib";
  std::string partial = ieco::test::classificationLib();
  for (std::string_view name : {"DFF_SIGCLK", "DFF_CLK"}) {
    partial.insert(partial.find(name), "UNUSED_");
  }
  writeText(partial_lib, partial);
  cfg.max_lib_paths = {partial_lib.string()};
  check(tv.attachFromOpenSta(cfg), "reattach partial OpenSTA library");
  ieco::test::checkMissingMaster(dv, tv, check);
  cfg.max_lib_paths = {lib.string()};
  check(tv.attachFromOpenSta(cfg), "restore complete OpenSTA library");
  ieco::test::checkLibertyClassification(dv, tv, check);
  tv.detach();
  ieco::test::checkDetachedEdits(dv, tv, check);
}

void checkSpefTrials(const fs::path& work_dir, ieco::EcoSession& session, const ieco::OpenStaAttachConfig& config) {
  using namespace ieco;
  constexpr auto late = CornerMode::kLate, early = CornerMode::kEarly;
  constexpr auto rise = RiseFall::kRise;
  auto& dv = session.design();
  auto& tv = session.timing();
  const auto spef = work_dir / "shared.spef";
  const std::string header = R"SPEF(*SPEF "IEEE 1481-1998"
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
)SPEF";
  writeText(spef, header + R"SPEF(*R_NET n_sck_a 0.120
*DRIVER u_sck_drv:Y
*CELL BUFX1
*C2_R1_C1 0.040 500.0 0.080
*LOADS
*RC u_spi_sck_pad:A 40.0
*END
*R_NET n_div_q 0.080
*DRIVER u_div_ff:Q
*CELL DFFNX1
*C2_R1_C1 0.030 500.0 0.050
*LOADS
*RC u_sck_drv:A 25.0
*END
*D_NET n_mosi_q 0.060
*CONN
*I u_mosi_ff:Q O
*I u_mosi_buf:A I
*CAP
1 u_mosi_ff:Q 0.020
2 u_mosi_buf:A 0.040
*RES
1 u_mosi_ff:Q u_mosi_buf:A 500.0
*END
*D_NET n_u2 0.090
*CONN
*I u_unrel_buf:Y O
*I u_unrel_ff2:D I
*CAP
1 n_u2:1 0.030
2 u_unrel_ff2:D 0.060
*RES
1 u_unrel_buf:Y n_u2:1 100.0
2 n_u2:1 u_unrel_ff2:D 200.0
*END
)SPEF");
  auto attach = [&](const OpenStaAttachConfig& cfg) {
    check(tv.attachFromOpenSta(cfg) && !tv.hasDualCorner(), "attach single-corner SPEF session");
    check(tv.readSpef(spef.string(), late), "read shared SPEF");
    tv.updateIncremental();
  };
  const auto pad = dv.findInst("u_spi_sck_pad"), sink = dv.findInstPin(pad, "A");
  const auto net = dv.pinNet(sink);
  const auto unrelated = dv.findInstPin(dv.findInst("u_unrel_buf"), "A");
  auto insertUnrelatedBuffer = [&] {
    check(dv.insertBuffer(dv.pinNet(unrelated), std::span<const PinId>(&unrelated, 1), dv.findMaster("BUFX1")).ok(),
          "unrelated paused topology edit with R_NET");
  };
  auto customTree = [&](PinId load) {
    NetRcTree tree;
    tree.net = dv.pinNet(load);
    tree.node_pins = {dv.netDriverPin(tree.net), load};
    tree.node_cap_f = {0.0, 20e-15};
    tree.segments = {{0, 1, 100.0, 0.0}};
    return tree;
  };
  auto outputPort = [&](NetId nid) {
    for (PinId pin : dv.netPins(nid)) {
      if (dv.pinIsIoPort(pin)) return pin;
    }
    return kInvalidId;
  };
  const auto din = dv.findNet("din"), din_load = dv.findInstPin(dv.findInst("u_div_ff"), "D");
  check(dv.pinNet(din_load) == din && dv.pinIsIoPort(dv.netDriverPin(din)), "expected input driver on din");
  const auto dout = dv.findNet("dout"), dout_port = outputPort(dout);
  check(dout_port != kInvalidId, "find dout port");
  for (bool add_pin_load : {false, true}) {
    auto cfg = config;
    cfg.sdc_path = (work_dir / "port_load.sdc").string();
    std::string sdc = "create_clock -period 400 [get_ports clk]\n";
    for (const std::string port : {"din", "dout"}) {
      sdc += "set_load -wire_load 0.010 [get_ports " + port + "]\n";
      if (add_pin_load) sdc += "set_load -pin_load 0.007 [get_ports " + port + "]\n";
      sdc += "set_load -subtract_pin_load 0.035 [get_nets " + port + "]\n";
    }
    writeText(cfg.sdc_path, sdc);
    attach(cfg);
    check(std::abs(tv.pinInputCap(dout_port, late, rise) - (add_pin_load ? 17e-15f : 10e-15f)) < 1e-18f,
          "expected external loads on dout");
    for (PinId load : {dout_port, din_load}) {
      const auto nid = dv.pinNet(load);
      const float baseline = tv.netTotalCap(nid, late);
      check(std::abs(baseline - 45e-15f) < 1e-18f, "subtract_pin_load must preserve external wire load");
      {
        TimingView::TrialScope scope(tv, {});
        tv.setNetRcTree(customTree(load));
        check(tv.netTotalCap(nid, late) == baseline, "pending RC tree lost external wire load");
        check(scope.evaluateTrialDetailed().valid, "evaluate RC tree with external port loads");
        check(tv.netTotalCap(nid, late) == baseline, "evaluated RC tree lost external wire load");
      }
      check(tv.netTotalCap(nid, late) == baseline, "rollback changed external wire load");
    }
  }
  for (const std::string option : {"-wire_load", "-subtract_pin_load", ""}) {
    auto cfg = config;
    cfg.sdc_path = (work_dir / "net_load.sdc").string();
    writeText(cfg.sdc_path, "create_clock -period 400 [get_ports clk]\nset_load " + option +
                                " 0.035 [get_nets n_sck_a]\n");
    attach(cfg);
    const float baseline = tv.netTotalCap(net, late);
    const float expected = option == "-subtract_pin_load" ? 35e-15f : 45e-15f;
    check(std::abs(baseline - expected) < 1e-18f, "set_load " + option + " must override the R_NET Pi");
    {
      ScopedCallbackPause pause(session.eventBus());
      EcoTransaction tx(dv);
      TimingView::TrialScope scope(tv, {});
      insertUnrelatedBuffer();
      check(tv.netTotalCap(net, late) == baseline, "paused edit lost set_load " + option);
      check(scope.evaluateTrialDetailed().valid, "evaluate net set_load trial");
      check(tv.netTotalCap(net, late) == baseline, "trial evaluation lost set_load " + option);
      tx.rollback();
    }
    check(tv.netTotalCap(net, late) == baseline, "rollback lost set_load " + option);
    {
      TimingView::TrialScope scope(tv, {});
      tv.setNetRcTree(customTree(sink));
      check(tv.netTotalCap(net, late) == baseline, "dirty RC tree overrode set_load " + option);
      check(scope.evaluateTrialDetailed().valid, "evaluate RC tree with set_load " + option);
      check(tv.netTotalCap(net, late) == baseline, "evaluated RC tree overrode set_load " + option);
    }
  }
  attach(config);
  const float cap = tv.netTotalCap(net, late), delay = tv.elmoreDelay(sink, late, rise);
  check(tv.hasNetRcTree(net) && std::abs(cap - 120e-15f) < 1e-18f && std::abs(delay - 40e-12f) < 1e-15f,
        "expected authoritative R_NET capacitance and Elmore delay");
  auto verifyReduced = [&](const std::string& context) {
    check(tv.elmoreDelay(sink, late, rise) == delay && tv.netTotalCap(net, late) == cap,
          context + " lost authoritative R_NET delay or capacitance");
  };
  for (bool resize : {false, true}) {
    {
      ScopedCallbackPause pause(session.eventBus());
      EcoTransaction tx(dv);
      TimingView::TrialScope scope(tv, {});
      if (resize) {
        check(dv.replaceMaster(pad, dv.findMaster("PDBSDU_X2")), "resize sink above R_NET cap");
      } else {
        insertUnrelatedBuffer();
      }
      auto verifyCap = [&] {
        check(std::abs(tv.netTotalCap(net, late) - (resize ? 150e-15f : cap)) < 1e-18f,
              "trial must use the larger of live pin and R_NET capacitance");
      };
      verifyCap();
      check(scope.evaluateTrialDetailed().valid, "evaluate paused R_NET trial");
      verifyCap();
      tx.rollback();
    }
    verifyReduced(resize ? "resize rollback" : "topology rollback");
  }

  for (bool new_sink : {false, true}) {
    {
      TimingView::TrialScope scope(tv, {});
      EcoTransaction tx(dv);
      PinId load = unrelated;
      if (new_sink) {
        const auto inst = dv.createInst("extra_load", dv.findMaster("BUFX1"), {9000, 0});
        load = dv.findInstPin(inst, "A");
      } else {
        check(dv.disconnectPin(load), "disconnect sink from source net");
      }
      check(dv.connectPin(load, net), "connect sink to R_NET");
      check(scope.evaluateTrialDetailed().valid, "evaluate rewired R_NET destination");
      tx.rollback();
    }
    verifyReduced("destination rollback");
    tv.updateIncremental();
    verifyReduced("update after destination rollback");
  }

  auto measure = [&](PinId load, CornerMode mode) {
    return std::pair{tv.netTotalCap(dv.pinNet(load), mode), tv.elmoreDelay(load, mode, rise)};
  };
  const auto buffer = dv.findInst("u_sck_drv"), input = dv.findInstPin(buffer, "A");
  const auto original = dv.instMaster(buffer), larger = dv.findMaster("BUFX2");
  const auto reduced = measure(input, late);
  check(std::abs(reduced.first - 80e-15f) < 1e-18f && std::abs(reduced.second - 25e-12f) < 1e-15f,
        "expected R_NET on the resizable buffer input");
  {
    TimingView::TrialScope scope(tv, {});
    EcoTransaction tx(dv);
    check(dv.replaceMaster(buffer, larger), "resize R_NET sink");
    const auto result = scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
    check(result.valid && result.actual_accuracy == TrialAccuracy::kFullIncremental, "full R_NET resize trial");
    check(measure(input, late) == reduced, "full resize trial lost R_NET");
    tx.rollback();
  }
  check(measure(input, late) == reduced, "full resize rollback lost R_NET");
  tv.updateIncremental();
  check(measure(input, late) == reduced, "update after full resize rollback lost R_NET");
  for (auto master : {larger, original}) {
    check(dv.replaceMaster(buffer, master), "commit R_NET sink resize");
    tv.updateIncremental();
    check(measure(input, late) == reduced, "committed resize lost R_NET");
  }

  {
    EcoTransaction tx(dv);
    TimingView::TrialScope scope(tv, {});
    tv.setNetRcTree(customTree(sink));
    check(std::abs(tv.elmoreDelay(sink, late, rise) - 3e-12f) < 1e-15f, "speculative tree replaces R_NET");
    check(scope.evaluateTrialDetailed().valid, "evaluate speculative R_NET replacement");
    tx.rollback();
  }
  verifyReduced("RC rollback");
  tv.updateIncremental();
  verifyReduced("update after RC rollback");

  const auto a = dv.findInstPin(dv.findInst("u_mosi_buf"), "A");
  const auto b = dv.findInstPin(dv.findInst("u_unrel_ff2"), "D");
  const auto a_late = measure(a, late), a_early = measure(a, early);
  const auto b_late = measure(b, late), b_early = measure(b, early);
  check(a_late == a_early && b_late == b_early && a_late.first > 60e-15f && b_late.first > 90e-15f &&
            a_late.second > 0 && b_late.second > 0, "both corners share detailed SPEF");
  const auto reduced_early = measure(sink, early);
  {
    EcoTransaction tx(dv);
    TimingView::TrialScope scope(tv, {});
    tv.setNetRcTree(customTree(a));
    tv.setNetRcTree(customTree(sink));
    tv.setNetRcTreeForCorner(early, customTree(b));
    check(scope.evaluateTrialDetailed().valid, "evaluate shared RC edits followed by an early split");
    tx.rollback();
  }
  check(measure(a, late) == a_late && measure(a, early) == a_early &&
            measure(b, late) == b_late && measure(b, early) == b_early,
        "rollback across early split lost detailed SPEF");
  verifyReduced("rollback across early split");
  check(measure(sink, early) == reduced_early, "rollback across early split changed early R_NET");
  for (bool committed_tree : {false, true}) {
    attach(config);
    if (committed_tree) {
      tv.setNetRcTree(customTree(a));
      tv.updateIncremental();
    }
    const auto before_late = measure(a, late), before_early = measure(a, early);
    {
      TimingView::TrialScope scope(tv, {});
      auto replacement = customTree(a);
      replacement.node_cap_f[1] = 50e-15;
      tv.setNetRcTree(replacement);
      tv.setNetRcTreeForCorner(early, customTree(b));
      // Roll back without evaluating or querying the pending RC edits.
    }
    auto verifyRollback = [&] {
      check(measure(a, late) == before_late && measure(a, early) == before_early,
            committed_tree ? "unevaluated split lost committed RC tree" : "unevaluated split lost shared SPEF");
      check(measure(b, late) == b_late && measure(b, early) == b_early, "unevaluated split lost second net SPEF");
    };
    verifyRollback();
    tv.updateIncremental();
    verifyRollback();
  }
  attach(config);
  auto verifyUntouched = [&] {
    check(measure(a, late) == a_late && measure(b, late) == b_late && measure(b, early) == b_early,
          "early split changed untouched detailed SPEF");
    verifyReduced("early corner split");
  };
  {
    EcoTransaction tx(dv);
    TimingView::TrialScope scope(tv, {});
    tv.setNetRcTreeForCorner(early, customTree(a));
    const auto trial = measure(a, early);
    check(std::abs(trial.first - 24e-15f) < 1e-18f && std::abs(trial.second - 2.4e-12f) < 1e-15f,
          "custom early RC must replace only the selected corner");
    verifyUntouched();
    check(scope.evaluateTrialDetailed().valid, "evaluate split SPEF trial");
    verifyUntouched();
    tx.rollback();
  }
  verifyUntouched();
  check(measure(a, early) == a_early, "rollback lost early SPEF on edited net");

  // A partial early read also splits the shared store.
  attach(config);
  const auto partial = work_dir / "partial_early.spef";
  const std::string partial_spef = header + R"SPEF(*D_NET n_mosi_q 0.020
*CONN
*I u_mosi_ff:Q O
*I u_mosi_buf:A I
*CAP
1 u_mosi_buf:A 0.020
*RES
1 u_mosi_ff:Q u_mosi_buf:A 100.0
*END
)SPEF";
  writeText(partial, partial_spef);
  check(tv.readSpef(partial.string(), early), "read partial early SPEF");
  tv.updateIncremental();
  verifyUntouched();
  const auto replaced = measure(a, early);
  check(std::abs(replaced.first - 24e-15f) < 1e-18f && std::abs(replaced.second - 2.4e-12f) < 1e-15f,
        "partial early SPEF must replace the named net");

  // Removing the late copy exposes whether the early store received the shared R_NET too.
  NetRcTree empty;
  empty.net = net;
  tv.setNetRcTreeForCorner(late, empty);
  tv.updateIncremental();
  check(tv.hasNetRcTree(net), "early split omitted the shared R_NET model");
  tv.clearNetParasitics(net);
  check(!tv.hasNetRcTree(net), "pending clear exposed stale R_NET data");

  // The partial file replaces n_mosi_q only. Keep the explicit tree on n_u2.
  attach(config);
  tv.setNetRcTree(customTree(b));
  tv.updateIncremental();
  const auto committed = measure(b, early);
  check(std::abs(committed.first - 23e-15f) < 1e-18f && std::abs(committed.second - 2.3e-12f) < 1e-15f,
        "expected committed shared RC tree on n_u2");
  check(tv.readSpef(partial.string(), early), "read partial early SPEF over committed RC");
  tv.updateIncremental();
  check(measure(b, early) == committed && measure(b, late) == committed,
        "partial early SPEF lost the committed tree on n_u2");
  check(measure(a, early) == replaced && measure(a, late) == a_late,
        "partial early SPEF must replace only the early n_mosi_q tree");

  auto explicit_mosi = customTree(a);
  explicit_mosi.node_cap_f[1] = 50e-15;
  // Fail before the header, or after parsing both a replacement and a new annotation.
  const auto malformed = work_dir / "malformed.spef";
  const auto malformed_after_net = work_dir / "malformed_after_net.spef";
  writeText(malformed, "*END\n");
  writeText(malformed_after_net, partial_spef + R"SPEF(*D_NET n_u1 0.030
*CONN
*I u_unrel_ff1:Q O
*I u_unrel_buf:A I
*CAP
1 u_unrel_buf:A 0.030
*RES
1 u_unrel_ff1:Q u_unrel_buf:A 100.0
*END
*D_NET n_u2
*END
)SPEF");
  const auto unannotated = dv.pinNet(unrelated);
  for (auto mode : {late, early}) {
    attach(config);
    const std::string context = mode == late ? "malformed late SPEF" : "malformed early SPEF";
    const auto before_late = measure(a, late), before_early = measure(a, early);
    const float arrival_late = tv.pinArrival(a, late, rise), arrival_early = tv.pinArrival(a, early, rise);
    check(before_late == before_early && std::abs(before_late.first - 64e-15f) < 1e-18f &&
              before_late.second > 0 && arrival_late > 0 && arrival_early > 0,
          "expected 60 fF wire plus 4 fF pin and timed n_mosi_q in both corners");
    const float pin_cap = tv.pinInputCap(unrelated, late, rise);
    check(!tv.hasNetRcTree(unannotated) && pin_cap > 0 && tv.netTotalCap(unannotated, late) == pin_cap &&
              tv.netTotalCap(unannotated, early) == pin_cap, "expected only pin capacitance on n_u1");
    check(!tv.readSpef(malformed_after_net.string(), mode), context + " should fail");
    auto checkUnchanged = [&] {
      check(measure(a, late) == before_late && measure(a, early) == before_early,
            context + " changed n_mosi_q SPEF capacitance or Elmore delay");
      check(tv.pinArrival(a, late, rise) == arrival_late && tv.pinArrival(a, early, rise) == arrival_early,
            context + " changed n_mosi_q arrival");
      check(!tv.hasNetRcTree(unannotated) && tv.netTotalCap(unannotated, late) == pin_cap &&
                tv.netTotalCap(unannotated, early) == pin_cap, context + " annotated n_u1");
    };
    checkUnchanged();
    tv.updateIncremental();
    checkUnchanged();

    // A failed early read must leave the corners sharing subsequent late reads.
    check(tv.readSpef(partial.string(), late), "read valid late SPEF after failure");
    tv.updateIncremental();
    check(measure(a, late) == replaced && measure(a, early) == replaced, context + " split the shared store");
  }

  for (auto mode : {late, early}) {
    attach(config);
    tv.setNetRcTree(explicit_mosi);
    tv.updateIncremental();
    const auto before_late = measure(a, late), before_early = measure(a, early);
    check(before_late == before_early && std::abs(before_late.first - 54e-15f) < 1e-18f &&
              before_late.second > 0, "expected committed n_mosi_q tree in both corners");
    for (const auto& path : {malformed, malformed_after_net}) {
      const std::string context = path.filename().string() + (mode == late ? " late" : " early");
      check(!tv.readSpef(path.string(), mode), context + " should fail");
      auto checkRestored = [&] {
        check(tv.hasNetRcTree(explicit_mosi.net), context + " lost the committed tree");
        check(measure(a, late) == before_late && measure(a, early) == before_early,
              context + " changed n_mosi_q capacitance or Elmore delay");
      };
      checkRestored();
      tv.updateIncremental();
      checkRestored();
    }
  }

  // Even a D_NET without devices replaces a committed tree in the shared store.
  const auto empty_spef = work_dir / "empty_net.spef";
  writeText(empty_spef, header + "*D_NET n_mosi_q 0.0\n*END\n");
  attach(config);
  tv.setNetRcTree(explicit_mosi);
  tv.updateIncremental();
  check(tv.readSpef(empty_spef.string(), late), "read empty D_NET over committed RC");
  tv.updateIncremental();
  check(tv.hasNetRcTree(explicit_mosi.net), "empty D_NET missing from shared store");
  for (auto mode : {late, early}) {
    check(tv.netTotalCap(explicit_mosi.net, mode) == tv.pinInputCap(a, mode, rise),
          "empty D_NET retained the committed wire capacitance");
  }

  for (auto mode : {early, late}) {
    attach(config);
    tv.setNetRcTree(explicit_mosi);
    tv.setNetRcTree(customTree(b));
    tv.updateIncremental();
    check(std::abs(tv.netTotalCap(explicit_mosi.net, mode) - 54e-15f) < 1e-18f, "committed n_mosi_q tree");
    check(tv.readSpef(partial.string(), mode), "replace explicit n_mosi_q tree with partial SPEF");
    auto checkReplacement = [&] {
      check(std::abs(tv.netTotalCap(explicit_mosi.net, early) - 24e-15f) < 1e-18f, "stale early n_mosi_q tree");
      const float expected_late = mode == early ? 54e-15f : 24e-15f;
      check(std::abs(tv.netTotalCap(explicit_mosi.net, late) - expected_late) < 1e-18f, "wrong late n_mosi_q tree");
    };
    checkReplacement();
    tv.updateIncremental();
    checkReplacement();
    check(measure(b, early) == committed && measure(b, late) == committed, "partial SPEF lost untouched n_u2 tree");
    {
      ScopedCallbackPause pause(session.eventBus());
      EcoTransaction tx(dv);
      TimingView::TrialScope scope(tv, {});
      insertUnrelatedBuffer();
      checkReplacement();
      tx.rollback();
    }
    if (mode == late) {
      // Splitting later must not resurrect the old shared tree in the early store.
      tv.setNetRcTreeForCorner(early, customTree(b));
      tv.updateIncremental();
      checkReplacement();
    }
  }

  // A late read supersedes pending edits in its own store only.
  attach(config);
  check(tv.readSpef(partial.string(), early), "split stores before pending late edits");
  tv.setNetRcTreeForCorner(late, explicit_mosi);
  tv.clearNetParasitics(net);
  check(tv.readSpef(spef.string(), late), "read late SPEF over a pending tree and clear");
  tv.updateIncremental();
  check(measure(a, late) == a_late, "pending tree displaced late SPEF");
  check(measure(a, early) == replaced, "late replacement changed early SPEF");
  verifyReduced("pending clear before late SPEF");

  attach(config);
  tv.setNetRcTree(customTree(b));
  tv.setNetRcTreeForCorner(early, customTree(a));
  tv.updateIncremental();
  check(measure(b, early) == committed && measure(b, late) == committed,
        "early split lost the pending shared RC tree");

  const auto spi_sck = dv.findNet("spi_sck"), spi_port = outputPort(spi_sck);
  check(spi_port != kInvalidId && dv.netDriverPin(spi_sck) == kInvalidId, "expected INOUT-only spi_sck driver");
  writeText(spef, header + R"SPEF(*R_NET spi_sck 0.100
*DRIVER u_spi_sck_pad:PAD
*CELL PDBSDU
*C2_R1_C1 0.040 500.0 0.060
*LOADS
*RC spi_sck 30.0
*END
)SPEF");
  check(tv.attachFromOpenSta(config), "attach without SPEF for early R_NET");
  tv.updateIncremental();
  const auto spi_late = measure(spi_port, late);
  const float spi_late_fall = tv.elmoreDelay(spi_port, late, RiseFall::kFall);
  check(tv.readSpef(spef.string(), early), "read INOUT R_NET into early corner");
  tv.updateIncremental();
  check(tv.hasNetRcTree(spi_sck), "missing early R_NET on spi_sck");
  check(std::abs(tv.netTotalCap(spi_sck, early) - 100e-15f) < 1e-18f, "early INOUT R_NET capacitance");
  for (auto rf : {rise, RiseFall::kFall}) {
    check(std::abs(tv.elmoreDelay(spi_port, early, rf) - 30e-12f) < 1e-15f, "early INOUT R_NET delay");
  }
  check(measure(spi_port, late) == spi_late && tv.elmoreDelay(spi_port, late, RiseFall::kFall) == spi_late_fall,
        "early R_NET changed late capacitance or delay");
  {
    ScopedCallbackPause pause(session.eventBus());
    EcoTransaction tx(dv);
    TimingView::TrialScope scope(tv, {});
    insertUnrelatedBuffer();
    check(std::abs(tv.netTotalCap(spi_sck, early) - 100e-15f) < 1e-18f, "paused trial lost early INOUT R_NET");
    tx.rollback();
  }
  attach(config);
  check(tv.hasNetRcTree(spi_sck), "missing R_NET on INOUT-driven spi_sck");
  check(std::abs(tv.elmoreDelay(spi_port, late, rise) - 30e-12f) < 1e-15f, "INOUT driver R_NET delay");
  check(std::abs(tv.elmoreDelay(spi_port, late, RiseFall::kFall) - 30e-12f) < 1e-15f, "late falling R_NET delay");
  check(std::abs(tv.elmoreDelay(spi_port, early, RiseFall::kFall) - 30e-12f) < 1e-15f, "shared falling R_NET delay");
  const float spi_cap = tv.netTotalCap(spi_sck, late);
  check(std::abs(spi_cap - 100e-15f) < 1e-18f, "INOUT driver R_NET capacitance");
  {
    ScopedCallbackPause pause(session.eventBus());
    EcoTransaction tx(dv);
    TimingView::TrialScope scope(tv, {});
    insertUnrelatedBuffer();
    check(tv.netTotalCap(spi_sck, late) == spi_cap, "paused trial lost INOUT driver R_NET capacitance");
    tx.rollback();
  }

  // Give the bidirectional PAD a separate driver so its load Elmore is observable.
  tv.detach();
  const auto pad_pin = dv.findInstPin(pad, "PAD"), pad_net = dv.pinNet(pad_pin);
  check(dv.pinDir(pad_pin) == PinDir::kInout && dv.connectPin(pad_pin, dv.findNet("n_u3q")),
        "connect INOUT pad as an R_NET load");
  writeText(spef, header + R"SPEF(*R_NET n_u3q 0.100
*DRIVER u_unrel_ff3:Q
*CELL DFFX1
*C2_R1_C1 0.040 500.0 0.060
*LOADS
*RC u_spi_sck_pad:PAD 30.0
*END
)SPEF");
  attach(config);
  const auto pad_baseline = measure(pad_pin, late);
  check(std::abs(pad_baseline.first - 100e-15f) < 1e-18f && std::abs(pad_baseline.second - 30e-12f) < 1e-15f,
        "expected standalone R_NET on INOUT pad");
  {
    TimingView::TrialScope scope(tv, {});
    EcoTransaction tx(dv);
    check(dv.replaceMaster(pad, dv.findMaster("PDBSDU_X2")), "resize INOUT pad");
    const auto result = scope.evaluateTrialDetailed(TrialAccuracy::kFullIncremental);
    check(result.valid && result.actual_accuracy == TrialAccuracy::kFullIncremental, "full INOUT resize trial");
    check(measure(pad_pin, late) == pad_baseline, "INOUT resize trial lost R_NET");
    tx.rollback();
  }
  check(measure(pad_pin, late) == pad_baseline, "INOUT resize rollback lost R_NET");
  tv.updateIncremental();
  check(measure(pad_pin, late) == pad_baseline, "update after INOUT resize rollback lost R_NET");
  tv.detach();
  check(dv.connectPin(pad_pin, pad_net), "restore INOUT pad connection");
}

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
    for (auto mode : {ieco::CornerMode::kLate, ieco::CornerMode::kEarly})
      check(tv.isClockPin(ff2_ck, mode) && !tv.isClockPin(ff2_d, mode), "clock and data roles in each OpenSTA corner");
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
    const auto hold_ends = tv.findPathEnds(ieco::CornerMode::kEarly, 1);
    check(!hold_ends.empty(), "findPathEnds must return a hold path");
    const auto detail = tv.globalMetricsDetailed();
    for (const auto& end : {ends.front(), hold_ends.front()}) {
      const float slack = tv.endpointWorstSlack(end.endpoint_pin, end.mode);
      const float wns = end.mode == ieco::CornerMode::kLate ? detail.raw_setup_wns : detail.raw_hold_wns;
      check(std::abs(slack - end.slack_s) < 1e-13f && std::abs(slack - wns) < 1e-13f,
            "worst endpoint slack must match the first path end and raw WNS");
    }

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

    // A structural edit to a sequential launch net must use clock-aware STA
    // even if the caller requests the local projection.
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
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          const auto ff1 = dv.findInst("u_core/u_ff1");
          ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&ff1, 1));
          const auto ins = dv.insertBuffer(qnet, std::span<const ieco::PinId>(&load, 1), m_b1);
          check(ins.ok(), "sequential structural trial insertion failed");
          tv.markDirtyNet(qnet);
          tv.markDirtyNet(ins.output_net);
          const auto normal = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kLocalProjection);
          check(normal.actual_accuracy == ieco::TrialAccuracy::kFullIncremental &&
                    normal.valid && normal.complete_requireds && normal.complete_drv,
                "rewiring CK-to-Q launch fanout must use complete clock-aware timing");
          const auto reference = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          check(std::abs(normal.metrics.setup_wns - reference.metrics.setup_wns) < 1e-13f &&
                    std::abs(normal.metrics.hold_wns - reference.metrics.hold_wns) < 1e-13f,
                "automatic full fallback must agree with explicit full trial");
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
          const auto full_m = scope.evaluateTrialDetailed(ieco::TrialAccuracy::kFullIncremental);
          const float tol = hold_tight ? 1e-13f : 3e-12f;
          check(std::abs(fast_m.setup_wns - full_m.metrics.setup_wns) < tol &&
                    std::abs(fast_m.hold_wns - full_m.metrics.hold_wns) < tol,
                hold_tight
                    ? "hold-tight sequential CK->Q trial must fall back and match full OpenSTA exactly"
                    : "hold-slack sequential CK->Q delta-launch trial must match full OpenSTA");
          tx.rollback();
        }
        const auto seq_after = tv.globalMetrics();
        check(std::abs(seq_after.setup_wns - seq_base.setup_wns) < 1e-13f &&
                  std::abs(seq_after.hold_wns - seq_base.hold_wns) < 1e-13f,
              "seq CK->Q trial rollback must leave zero timing drift");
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

    // The same late-corner pair was equivalent above. Change only ICGX4's early latch polarity.
    {
      const auto path = work_dir / "icg_min.lib";
      auto lib = makeLiberty("icg_min", 0.77, 0.0, 0.55);
      const auto enable = lib.find("enable : \"!CK\"", lib.find("cell (ICGX4)"));
      check(enable != std::string::npos, "missing ICGX4 latch enable");
      lib.erase(lib.find('!', enable), 1);
      writeText(path, lib);
      auto cfg = ocfg;
      cfg.min_lib_paths = {path.string()};
      check(tv.attachFromOpenSta(cfg) && tv.hasDualCorner(), "attach asymmetric early ICGs");
      for (auto mid : {m_icg05, m_icg4})
        check(tv.isMasterClockGating(mid) && tv.equivMasters(mid) == std::vector<ieco::MasterId>{mid},
              "early latch polarity must isolate otherwise equivalent clock gates");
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
      const auto large = limits.find("max_capacitance : 0.250;");
      limits.replace(limits.find("300.0", large), 5, "450.0");
      limits.insert(limits.find("capacitance : 0.008;"), "fanout_load : 2; ");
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
      // Exercise every accessor as the first query after a suppressed callback.
      const auto input = dv.findInstPin(u_b1, "A"), upstream = dv.pinNet(input);
      const auto mode = ieco::CornerMode::kLate;
      const auto rf = ieco::RiseFall::kRise;
      tv.setNetRcTree({upstream, {dv.netDriverPin(upstream), input, ap}, {0, 10e-15, 0},
                       {{0, 1, 1000, 0}, {0, 2, 100, 0}}});
      tv.updateIncremental();
      const float old_cap = tv.netTotalCap(upstream, mode);
      const float old_delay = tv.elmoreDelay(input, mode, rf);
      auto electrical = [&] {
        return std::vector<float>{tv.pinMaxSlewLimit(b1_y), tv.pinMaxCapLimit(b1_y), tv.pinMaxFanoutLimit(b1_y),
                                  tv.pinFanoutLoad(input), tv.pinInputCap(input, mode, rf), tv.netTotalCap(upstream, mode),
                                  tv.elmoreDelay(input, mode, rf)};
      };
      const auto baseline = electrical();
      check(dv.replaceMaster(u_b1, m_b2), "establish upsize reference");
      tv.updateIncremental();
      const auto upsized = electrical();
      check(dv.replaceMaster(u_b1, m_b1), "restore upsize reference");
      tv.updateIncremental();
      {
        ieco::TimingView::TrialScope trial(tv, {});
        ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
        ieco::EcoTransaction tx(dv);
        check(dv.replaceMaster(u_b1, m_b2) && electrical() == upsized, "live trial electrical values");
        tx.rollback();
      }
      check(electrical() == baseline, "trial rollback changed electrical values");
      auto pausedQuery = [&](auto query, float expected, float tolerance, const std::string& name) {
        const float original = query();
        {
          ieco::TimingView::TrialScope trial(tv, {});
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction tx(dv);
          check(dv.replaceMaster(u_b1, m_b2), "paused trial upsize for " + name);
          check(std::abs(query() - expected) < tolerance, "stale trial " + name + " before evaluation");
          tx.rollback();
        }
        check(query() == original, "trial rollback lost original " + name);
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          check(dv.replaceMaster(u_b1, m_b2), "paused upsize for " + name);
        }
        const float value = query();
        check(tv.isAttached() && std::abs(value - expected) < tolerance, "stale " + name + " after paused upsize");
        check(dv.replaceMaster(u_b1, m_b1), "restore after " + name);
        tv.updateIncremental();
      };
      pausedQuery([&] { return tv.pinMaxSlewLimit(b1_y); }, 450e-12f, 1e-14f, "slew limit");
      pausedQuery([&] { return tv.pinMaxCapLimit(b1_y); }, 250e-15f, 1e-17f, "cap limit");
      pausedQuery([&] { return tv.pinMaxFanoutLimit(b1_y); }, 6, 1e-5f, "fanout limit");
      pausedQuery([&] { return tv.pinFanoutLoad(input); }, 2, 1e-5f, "fanout load");
      pausedQuery([&] { return tv.pinInputCap(input, mode, rf); }, 8e-15f, 1e-17f, "input cap");
      pausedQuery([&] { return tv.netTotalCap(upstream, mode); }, old_cap + 4e-15f, 1e-17f, "net capacitance");
      pausedQuery([&] { return tv.elmoreDelay(input, mode, rf); }, old_delay + 4e-12f, 1e-14f, "Elmore delay");
      {
        ieco::EcoTransaction tx(dv);
        check(dv.destroyNet(upstream), "temporarily delete a net with RC");
        (void)tv.isClockPin(input);
        check(!tv.hasNetRcTree(upstream), "deleted net exposed stale RC");
        tx.rollback();
      }
      check(std::abs(tv.elmoreDelay(input, mode, rf) - old_delay) < 1e-14f && tv.hasNetRcTree(upstream),
            "query during transaction lost RC on rollback");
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
    pin(A) { direction : input; capacitance : 0.020; max_transition : 100.0; }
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
        // Keep 36 loads, above the fast swap's input invalidation threshold.
        for (int i = 36; i < kLoads; ++i)
          check(dv.disconnectPin(dv.findInstPin(dv.findInst("u_ld_" + std::to_string(i)), "A")), "trim fanout");
        const auto load = dv.findInst("u_ld_0"), sink = dv.findInstPin(load, "A");
        ieco::NetRcTree tree;
        tree.net = n_big;
        tree.node_pins.push_back(dv.netDriverPin(n_big));
        for (auto pin : dv.netPins(n_big)) {
          if (pin == tree.node_pins.front()) continue;
          tree.segments.push_back({0, static_cast<uint32_t>(tree.node_pins.size()), 1000.0, 0.0});
          tree.node_pins.push_back(pin);
        }
        check(tree.segments.size() == 36, "expected 36 resistive branches");
        tree.node_cap_f.resize(tree.node_pins.size(), 5e-15);
        tv.setNetRcTree(tree);
        tv.updateIncremental();
        auto delay = [&] { return tv.elmoreDelay(sink, ieco::CornerMode::kLate, ieco::RiseFall::kRise); };
        const float baseline = delay();
        check(std::abs(baseline - 15e-12f) < 1e-15f, "36-load baseline Elmore delay");
        for (auto accuracy : {ieco::TrialAccuracy::kLocalProjection, ieco::TrialAccuracy::kFullIncremental}) {
          {
            ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
            ieco::EcoTransaction tx(dv);
            ieco::TimingView::TrialScope scope(tv, std::span<const ieco::InstId>(&load, 1));
            check(dv.replaceMaster(load, m_buf4), "upsize high-fanout sink");
            check(std::abs(delay() - (baseline + 10e-12f)) < 1e-15f, "stale speculative Elmore delay");
            const auto result = scope.evaluateTrialDetailed(accuracy);
            check(result.valid && result.actual_accuracy == accuracy, "unexpected high-fanout trial accuracy");
            tx.rollback();
          }
          check(delay() == baseline, "high-fanout rollback retained speculative Elmore delay");
        }
        {
          ieco::ScopedCallbackPause pause(sess_opensta.eventBus());
          ieco::EcoTransaction outer_tx(dv);
          ieco::TimingView::TrialScope outer(tv, {});
          {
            ieco::EcoTransaction inner_tx(dv);
            ieco::TimingView::TrialScope inner(tv, std::span<const ieco::InstId>(&load, 1));
            check(dv.replaceMaster(load, m_buf4) && delay() > baseline, "nested sink upsize");
            check(inner.evaluateTrialDetailed().valid, "nested Elmore evaluation");
            inner_tx.commit();
          }
          outer_tx.rollback();
        }
        check(delay() == baseline, "outer rollback retained child Elmore delay");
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
MACRO PDBSDU_X2
  CLASS PAD ; SIZE 2.0 BY 2.0 ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN PAD DIRECTION INOUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 1.8 0.1 1.9 0.2 ; END END PAD
END PDBSDU_X2
END LIBRARY
)LEF");

        auto makeGcLib = [](const std::string& name, double scale, const char* large_pad_cap = "0.020") {
          auto d = [&](double v) { return std::to_string(v * scale); };
          std::string lib = "library(" + name + ") {\n"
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
              "  }\n";
          for (auto [pad, cap] : {std::pair{"PDBSDU", "0.010"}, std::pair{"PDBSDU_X2", large_pad_cap}}) {
            lib +=
              "  cell(" + std::string(pad) + ") {\n"
              "    area : 20.0;\n"
              "    pad_cell : true;\n"
              "    pin(A) { direction : input; capacitance : " + std::string(cap) + "; }\n"
              "    pin(PAD) { direction : inout; function : \"A\"; max_capacitance : 1.000;\n"
              "      timing() { related_pin : \"A\"; timing_sense : positive_unate;\n"
              "        cell_rise(t2x2) { values(\"" + d(60) + ", " + d(110) + "\", \"" + d(75) + ", " + d(135) + "\"); }\n"
              "        cell_fall(t2x2) { values(\"" + d(58) + ", " + d(105) + "\", \"" + d(72) + ", " + d(130) + "\"); }\n"
              "        rise_transition(t2x2) { values(\"" + d(25) + ", " + d(55) + "\", \"" + d(32) + ", " + d(70) + "\"); }\n"
              "        fall_transition(t2x2) { values(\"" + d(24) + ", " + d(52) + "\", \"" + d(30) + ", " + d(68) + "\"); }\n"
              "      }\n"
              "    }\n"
              "  }\n";
          }
          return lib + "}\n";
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
        const auto trial_lib = work_dir / "spef_trial.lib";
        writeText(trial_lib, makeGcLib("spef_trial", 1.0, "0.150"));
        ieco::OpenStaAttachConfig trial_cfg;
        trial_cfg.max_lib_paths = {trial_lib.string()};
        trial_cfg.sdc_path = gc_sdc_setup_nogen.string();
        trial_cfg.thread_count = 2;
        checkSpefTrials(work_dir, gc_sess, trial_cfg);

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
            // Only the late scene has wire capacitance. Both scenes must
            // follow the live sink even before paused edits are evaluated.
            for (bool resize : {false, true}) {
              {
                ieco::ScopedCallbackPause pause(gc_sess.eventBus());
                ieco::EcoTransaction tx(gdv);
                ieco::TimingView::TrialScope scope(gtv, {});
                if (resize) {
                  check(gdv.replaceMaster(g_pad, gdv.findMaster("PDBSDU_X2")), "resize SPEF sink");
                } else {
                  check(gdv.insertBuffer(g_n_u1, std::span<const ieco::PinId>(&g_ubuf_a, 1), gm_b1).ok(),
                        "unrelated topology edit during SPEF trial");
                }
                auto verifyCap = [&] {
                  const float pin_cap = resize ? 20e-15f : 10e-15f;
                  check(std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) - (120e-15f + pin_cap)) < 1e-18f,
                        "trial lost late SPEF wire or live pin cap");
                  check(std::abs(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kEarly) - pin_cap) < 1e-18f,
                        "late SPEF leaked into early trial cap");
                };
                verifyCap();
                check(scope.evaluateTrialDetailed().valid, "evaluate paused SPEF trial");
                verifyCap();
                tx.rollback();
              }
              check(gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kLate) == spef_late_only_cap &&
                        gtv.netTotalCap(g_n_sck_a, ieco::CornerMode::kEarly) == pre_sck_cap_e,
                    "SPEF rollback changed baseline capacitance");
            }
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
    }
    sess_opensta.flushAllAndDetach();
    sess_ista.flushAllAndDetach();
    testTrialSyncedTopoSeqAndPausedSync(work_dir);
    testSequentialFastEquivSwap(work_dir);
    testTransparentLatchLoopAndBorrowClassification(work_dir);
    testPinThreeStateAndSequentialSync(work_dir);
    testOpaqueEtmCorners(work_dir);
    testLinkAndCornerChecks(work_dir);
    fs::remove_all(work_dir);
    std::cout << "ieco_opensta_inc_test PASSED\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    fs::remove_all(work_dir);
    return 1;
  }
}
