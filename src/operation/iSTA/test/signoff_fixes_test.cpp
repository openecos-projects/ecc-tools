// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "Config.hpp"
#include "DataManager.hpp"
#include "DelayCalculator.hpp"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "Logger.hpp"
#include "PathAnalyzer.hpp"
#include "ReadLiberty.hpp"
#include "SdcCommand.hpp"
#include "TimingAnalyzer.hpp"
#include "network/LinkNetwork.hpp"

using namespace ista;

namespace {

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void requireNear(double actual, double expected, const std::string& label, double tol = 1e-6)
{
  if (!std::isfinite(actual) || std::fabs(actual - expected) > tol) {
    throw std::runtime_error(label + ": expected " + std::to_string(expected) + ", got " + std::to_string(actual));
  }
}

constexpr const char* kSignoffTestLiberty = R"(library(signoff_test_lib) {
  technology (cmos);
  delay_model : table_lookup;
  time_unit : "1ns";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  leakage_power_unit : "1nW";
  capacitive_load_unit (1, pf);
  nom_process : 1.0;
  nom_temperature : 25.0;
  nom_voltage : 1.0;
  slew_lower_threshold_pct_rise : 20;
  slew_upper_threshold_pct_rise : 80;
  slew_lower_threshold_pct_fall : 20;
  slew_upper_threshold_pct_fall : 80;
  input_threshold_pct_rise : 50;
  input_threshold_pct_fall : 50;
  output_threshold_pct_rise : 50;
  output_threshold_pct_fall : 50;

  cell(INV) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.01; }
    pin(Y) {
      direction : output;
      function : "!A";
      timing() {
        related_pin : "A";
        timing_sense : negative_unate;
        cell_rise(scalar) { values("0.10"); }
        rise_transition(scalar) { values("0.05"); }
        cell_fall(scalar) { values("0.12"); }
        fall_transition(scalar) { values("0.05"); }
      }
    }
  }

  cell(BUF) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.01; }
    pin(Y) {
      direction : output;
      function : "A";
      timing() {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise(scalar) { values("0.15"); }
        rise_transition(scalar) { values("0.05"); }
        cell_fall(scalar) { values("0.18"); }
        fall_transition(scalar) { values("0.05"); }
      }
    }
  }

  cell(MUX2) {
    area : 2.0;
    pin(A) { direction : input; capacitance : 0.01; }
    pin(B) { direction : input; capacitance : 0.01; }
    pin(Y) {
      direction : output;
      function : "A | B";
      timing() {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise(scalar) { values("0.10"); }
        rise_transition(scalar) { values("0.05"); }
        cell_fall(scalar) { values("0.10"); }
        fall_transition(scalar) { values("0.05"); }
      }
      timing() {
        related_pin : "B";
        timing_sense : positive_unate;
        cell_rise(scalar) { values("0.10"); }
        rise_transition(scalar) { values("0.05"); }
        cell_fall(scalar) { values("0.10"); }
        fall_transition(scalar) { values("0.05"); }
      }
    }
  }

  cell(DFF) {
    area : 4.0;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; clock : true; capacitance : 0.02; }
    pin(D) {
      direction : input;
      capacitance : 0.01;
      timing() {
        related_pin : "CK";
        timing_type : setup_rising;
        rise_constraint(scalar) { values("0.20"); }
        fall_constraint(scalar) { values("0.20"); }
      }
      timing() {
        related_pin : "CK";
        timing_type : hold_rising;
        rise_constraint(scalar) { values("0.05"); }
        fall_constraint(scalar) { values("0.05"); }
      }
    }
    pin(Q) {
      direction : output;
      function : "IQ";
      timing() {
        related_pin : "CK";
        timing_type : rising_edge;
        timing_sense : non_unate;
        cell_rise(scalar) { values("0.30"); }
        rise_transition(scalar) { values("0.05"); }
        cell_fall(scalar) { values("0.35"); }
        fall_transition(scalar) { values("0.05"); }
      }
    }
  }

  cell(DPSRAM_2P) {
    area : 50.0;
    is_macro_cell : true;
    pin(CLKA) { direction : input; clock : true; capacitance : 0.05; }
    pin(CLKB) { direction : input; clock : true; capacitance : 0.05; }
    pin(DINA) {
      direction : input;
      capacitance : 0.02;
      timing() {
        related_pin : "CLKA";
        timing_type : setup_rising;
        rise_constraint(scalar) { values("0.25"); }
        fall_constraint(scalar) { values("0.25"); }
      }
      timing() {
        related_pin : "CLKA";
        timing_type : hold_rising;
        rise_constraint(scalar) { values("0.06"); }
        fall_constraint(scalar) { values("0.06"); }
      }
    }
    pin(DOUTA) {
      direction : output;
      timing() {
        related_pin : "CLKA";
        timing_type : rising_edge;
        timing_sense : non_unate;
        cell_rise(scalar) { values("0.40"); }
        rise_transition(scalar) { values("0.06"); }
        cell_fall(scalar) { values("0.45"); }
        fall_transition(scalar) { values("0.06"); }
      }
    }
    pin(DINB) {
      direction : input;
      capacitance : 0.02;
      timing() {
        related_pin : "CLKB";
        timing_type : setup_rising;
        rise_constraint(scalar) { values("0.28"); }
        fall_constraint(scalar) { values("0.28"); }
      }
      timing() {
        related_pin : "CLKB";
        timing_type : hold_rising;
        rise_constraint(scalar) { values("0.07"); }
        fall_constraint(scalar) { values("0.07"); }
      }
    }
    pin(DOUTB) {
      direction : output;
      timing() {
        related_pin : "CLKB";
        timing_type : rising_edge;
        timing_sense : non_unate;
        cell_rise(scalar) { values("0.50"); }
        rise_transition(scalar) { values("0.06"); }
        cell_fall(scalar) { values("0.55"); }
        fall_transition(scalar) { values("0.06"); }
      }
    }
  }
}
)";

struct NetlistSession
{
  std::filesystem::path directory;
  std::unique_ptr<idb::LibLibrary> raw_lib;

  NetlistSession()
  {
    char pattern[] = "/tmp/ista-signoff-XXXXXX";
    char* created = mkdtemp(pattern);
    require(created != nullptr, "failed to create temp dir");
    directory = created;

    const auto lib_path = directory / "test.lib";
    std::ofstream(lib_path) << kSignoffTestLiberty;
    idb::LibertyReader reader(lib_path.c_str());
    require(reader.readLib() && reader.linkLib(), "failed to parse test liberty");
    raw_lib = reader.takeLib();

    DataManager::initInst();
    SdcCommand::initInst();
    sdc::registerSdcCommands(SdcCommand::getInst());
    auto& db = STADM.getDatabase();
    ReadLiberty lib_reader(db.liberty(), db.network());
    lib_reader.readLibraryInfo({raw_lib.get()});
    for (const auto& cell : raw_lib->get_cells()) {
      db.liberty().get_cell_map()[cell->get_cell_name()] = lib_reader.readCell(cell.get());
    }
    STADM.getConfig().thread_number = 1;
    STADM.getConfig().path_report_number = 50;
    STADM.getConfig().endpoint_path_report_number = 5;
    STADM.getConfig().has_timing_report_slack_lesser_than = true;
    STADM.getConfig().timing_report_slack_lesser_than = 1000.0;
  }

  ~NetlistSession()
  {
    SdcCommand::destroyInst();
    DataManager::destroyInst();
    std::error_code ec;
    std::filesystem::remove_all(directory, ec);
  }

  Database& db() { return STADM.getDatabase(); }

  void addPort(const std::string& name, PinDirection dir)
  {
    auto& pin = db().network().pins()[name];
    pin.set_full_name(db().strings(), name);
    pin.set_pin_name(db().strings(), name);
    pin.set_instance_name(db().strings(), "");
    pin.set_is_port(true);
    pin.set_direction(dir);
  }

  void addInstance(const std::string& inst_name, const std::string& cell_name)
  {
    auto& inst = db().network().instances()[inst_name];
    inst.set_instance_name(inst_name);
    inst.set_cell_name(cell_name);
    const auto& cell = db().liberty().get_cell_map().at(cell_name);
    for (const auto& [port_name, port] : cell.get_port_map()) {
      const std::string full = inst_name + ":" + port_name;
      auto& pin = db().network().pins()[full];
      pin.set_full_name(db().strings(), full);
      pin.set_pin_name(db().strings(), port_name);
      pin.set_instance_name(db().strings(), inst_name);
      pin.set_is_port(false);
      pin.set_direction(port.get_is_output() ? PinDirection::kOutput : PinDirection::kInput);
      inst.get_pin_name_list().push_back(full);
    }
  }

  void addNet(const std::string& net_name, const std::vector<std::string>& pins)
  {
    auto& net = db().network().nets()[net_name];
    net.set_net_name(net_name);
    net.set_pin_name_list(pins);
    for (const auto& pin : pins) {
      db().network().pins().at(pin).set_net_name(db().strings(), net_name);
    }
  }

  void linkAndAnalyze(const std::string& sdc)
  {
    LinkNetwork(db().network(), db().liberty(), false).link();
    require(SdcCommand::getInst().evalString(sdc) == TCL_OK, "SDC evaluation failed:\n" + sdc);
    DelayCalculator delay(db(), STADM.getConfig());
    TimingAnalyzer analyzer(db(), delay, false, 1);
    analyzer.analyze();
  }

  struct PathSummary
  {
    double arrival = 0.0;
    double required = 0.0;
    double slack = 0.0;
    std::string launch_clock;
    std::string capture_clock;
  };

  std::optional<PathSummary> findPath(AnalysisType type, const std::string& start_inst_or_port,
                                      const std::string& end_inst_or_port)
  {
    auto matchEndpoint = [](const std::string& full, const std::string& prefix) {
      return full == prefix || full.starts_with(prefix + ":");
    };
    std::optional<PathSummary> best;
    for (auto& group : db().pathGroups()) {
      for (auto& [endpoint, list] : group.endpointPaths()) {
        for (auto& path : list) {
          if (path.get_analysis_type() != type) {
            continue;
          }
          if (matchEndpoint(path.get_start_point(), start_inst_or_port)
              && matchEndpoint(path.get_end_point(), end_inst_or_port)) {
            const double arrival = type == AnalysisType::kMax ? path.get_required_time() - path.get_slack()
                                                              : path.get_required_time() + path.get_slack();
            if (!best.has_value() || path.get_slack() < best->slack) {
              best = PathSummary{arrival, path.get_required_time(), path.get_slack(), path.get_clock_name(),
                                 path.get_capture_clock_name()};
            }
          }
        }
      }
    }
    return best;
  }
};

// STA-01: Dual-port SRAM preserves BOTH CLKA and CLKB launch/check paths and stops CLKB from leaking into data cones.
void testDualPortSramMultiClock(bool clock_a_enabled)
{
  NetlistSession session;
  session.addPort("clka", PinDirection::kInput);
  session.addPort("clkb", PinDirection::kInput);
  session.addPort("ina", PinDirection::kInput);
  session.addPort("inb", PinDirection::kInput);
  session.addPort("outa", PinDirection::kOutput);
  session.addPort("outb", PinDirection::kOutput);

  session.addInstance("reg_a0", "DFF");
  session.addInstance("reg_a1", "DFF");
  session.addInstance("reg_b0", "DFF");
  session.addInstance("reg_b1", "DFF");
  session.addInstance("buf_a", "BUF");
  session.addInstance("buf_b", "BUF");
  session.addInstance("u_sram", "DPSRAM_2P");

  session.addNet("n_clka", {"clka", "reg_a0:CK", "reg_a1:CK", "u_sram:CLKA"});
  session.addNet("n_clkb", {"clkb", "reg_b0:CK", "reg_b1:CK", "u_sram:CLKB"});
  session.addNet("n_ina", {"ina", "reg_a0:D"});
  session.addNet("n_inb", {"inb", "reg_b0:D"});
  session.addNet("n_dina", {"reg_a0:Q", "u_sram:DINA"});
  session.addNet("n_dinb", {"reg_b0:Q", "u_sram:DINB"});
  session.addNet("n_douta", {"u_sram:DOUTA", "buf_a:A"});
  session.addNet("n_douta_b", {"buf_a:Y", "reg_a1:D"});
  session.addNet("n_doutb", {"u_sram:DOUTB", "buf_b:A"});
  session.addNet("n_doutb_b", {"buf_b:Y", "reg_b1:D"});
  session.addNet("n_outa", {"reg_a1:Q", "outa"});
  session.addNet("n_outb", {"reg_b1:Q", "outb"});

  std::string sdc;
  if (clock_a_enabled) {
    sdc += "create_clock -name clka -period 10.0 -waveform {0 5.0} [get_ports clka]\n";
    sdc += "set_input_delay 0.5 -clock clka [get_ports ina]\n";
    sdc += "set_output_delay 0.5 -clock clka [get_ports outa]\n";
  }
  sdc += "create_clock -name clkb -period 8.0 -waveform {0 4.0} [get_ports clkb]\n";
  sdc += "set_propagated_clock [all_clocks]\n";
  sdc += "set_input_delay 0.5 -clock clkb [get_ports inb]\n";
  sdc += "set_output_delay 0.5 -clock clkb [get_ports outb]\n";

  session.linkAndAnalyze(sdc);

  // CLKB must stop at u_sram:CLKB and NEVER leak into u_sram:DOUTB or buf_b:Y.
  const auto& pts = session.db().graph().points();
  require(pts.at("u_sram:CLKB").get_is_clock_point(), "STA-01: u_sram:CLKB must be a clock point");
  require(!pts.at("u_sram:DOUTB").get_is_clock_point(), "STA-01: CLKB leaked past u_sram:CLKB into u_sram:DOUTB");
  require(!pts.at("buf_b:Y").get_is_clock_point(), "STA-01: CLKB leaked into downstream data cone buf_b:Y");

  // Port B launch & check paths must match OpenSTA oracle to < 1e-6 ns.
  auto sram_b_max = session.findPath(AnalysisType::kMax, "u_sram", "reg_b1");
  require(sram_b_max.has_value(), "STA-01: missing u_sram (CLKB) -> reg_b1 setup path");
  requireNear(sram_b_max->arrival, 0.73, "STA-01 u_sram->reg_b1 max arrival");
  requireNear(sram_b_max->required, 7.80, "STA-01 u_sram->reg_b1 max required");
  requireNear(sram_b_max->slack, 7.07, "STA-01 u_sram->reg_b1 max slack");
  require(sram_b_max->launch_clock == "clkb" && sram_b_max->capture_clock == "clkb", "STA-01 port B clock mismatch");

  auto sram_b_min = session.findPath(AnalysisType::kMin, "u_sram", "reg_b1");
  require(sram_b_min.has_value(), "STA-01: missing u_sram (CLKB) -> reg_b1 hold path");
  requireNear(sram_b_min->arrival, 0.65, "STA-01 u_sram->reg_b1 min arrival");
  requireNear(sram_b_min->required, 0.05, "STA-01 u_sram->reg_b1 min required");
  requireNear(sram_b_min->slack, 0.60, "STA-01 u_sram->reg_b1 min slack");

  auto reg_b_to_sram_max = session.findPath(AnalysisType::kMax, "reg_b0", "u_sram");
  require(reg_b_to_sram_max.has_value(), "STA-01: missing reg_b0 -> u_sram (DINB) setup path");
  requireNear(reg_b_to_sram_max->slack, 7.37, "STA-01 reg_b0->u_sram max slack");

  if (clock_a_enabled) {
    auto sram_a_max = session.findPath(AnalysisType::kMax, "u_sram", "reg_a1");
    require(sram_a_max.has_value(), "STA-01: missing u_sram (CLKA) -> reg_a1 setup path");
    requireNear(sram_a_max->arrival, 0.63, "STA-01 u_sram->reg_a1 max arrival");
    requireNear(sram_a_max->required, 9.80, "STA-01 u_sram->reg_a1 max required");
    requireNear(sram_a_max->slack, 9.17, "STA-01 u_sram->reg_a1 max slack");
    require(sram_a_max->launch_clock == "clka" && sram_a_max->capture_clock == "clka", "STA-01 port A clock mismatch");
  } else {
    require(!session.findPath(AnalysisType::kMax, "u_sram", "reg_a1").has_value(),
            "STA-01: unclocked CLKA must not launch reg_a1");
  }
}

// STA-02: Unbuffered ripple-divider FF (div_ff:Q -> dst_ff:CK directly) preserves outgoing net arc.
void testUnbufferedDividerClockArc()
{
  NetlistSession session;
  session.addPort("clk", PinDirection::kInput);
  session.addPort("d_in", PinDirection::kInput);
  session.addPort("q_out", PinDirection::kOutput);

  session.addInstance("div_ff", "DFF");
  session.addInstance("fb_inv", "INV");
  session.addInstance("src_ff", "DFF");
  session.addInstance("data_buf", "BUF");
  session.addInstance("dst_ff", "DFF");

  session.addNet("n_clk", {"clk", "div_ff:CK", "src_ff:CK"});
  session.addNet("n_d_in", {"d_in", "src_ff:D"});
  session.addNet("n_clk_div", {"div_ff:Q", "fb_inv:A", "dst_ff:CK"});
  session.addNet("n_fb_d", {"fb_inv:Y", "div_ff:D"});
  session.addNet("n_q_src", {"src_ff:Q", "data_buf:A"});
  session.addNet("n_d_dst", {"data_buf:Y", "dst_ff:D"});
  session.addNet("n_q_out", {"dst_ff:Q", "q_out"});

  session.linkAndAnalyze(
      "create_clock -name clk -period 10.0 -waveform {0 5.0} [get_ports clk]\n"
      "create_generated_clock -name clk_div2 -source [get_pins div_ff/CK] -divide_by 2 [get_pins div_ff/Q]\n"
      "set_propagated_clock [all_clocks]\n"
      "set_input_delay 0.5 -clock clk [get_ports d_in]\n"
      "set_output_delay 0.5 -clock clk_div2 [get_ports q_out]\n");

  require(session.db().graph().points().at("dst_ff:CK").has_clock_state("clk_div2"),
          "STA-02: clk_div2 did not reach dst_ff:CK through unbuffered divider net");

  auto s2d_max = session.findPath(AnalysisType::kMax, "src_ff", "dst_ff");
  require(s2d_max.has_value(), "STA-02: missing src_ff -> dst_ff setup path");
  requireNear(s2d_max->slack, 9.57, "STA-02 src_ff->dst_ff max slack");

  auto s2d_min = session.findPath(AnalysisType::kMin, "src_ff", "dst_ff");
  require(s2d_min.has_value(), "STA-02: missing src_ff -> dst_ff hold path");
  requireNear(s2d_min->arrival, 0.45, "STA-02 src_ff->dst_ff min arrival");
  requireNear(s2d_min->required, 0.35, "STA-02 src_ff->dst_ff min required");
  requireNear(s2d_min->slack, 0.10, "STA-02 src_ff->dst_ff min slack");

  auto d2o_max = session.findPath(AnalysisType::kMax, "dst_ff", "q_out");
  require(d2o_max.has_value(), "STA-02: missing dst_ff -> q_out setup path");
  requireNear(d2o_max->arrival, 0.65, "STA-02 dst_ff->q_out max arrival");
  requireNear(d2o_max->required, 19.80, "STA-02 dst_ff->q_out max required");
  requireNear(d2o_max->slack, 19.15, "STA-02 dst_ff->q_out max slack");
}

// STA-03a: Multi-clock design with implicit master & -divide_by 1 -invert (T/2 edge {5, 10}).
void testGeneratedClockImplicitMasterHalfCycleInvert()
{
  NetlistSession session;
  session.addPort("clk1", PinDirection::kInput);
  session.addPort("clk2", PinDirection::kInput);
  session.addPort("d_in", PinDirection::kInput);
  session.addPort("q_out", PinDirection::kOutput);
  session.addPort("q_aux", PinDirection::kOutput);

  session.addInstance("clk_inv", "INV");
  session.addInstance("src_ff", "DFF");
  session.addInstance("data_buf", "BUF");
  session.addInstance("dst_ff", "DFF");
  session.addInstance("aux_ff", "DFF");

  session.addNet("n_clk1", {"clk1", "clk_inv:A", "src_ff:CK"});
  session.addNet("n_clk1_inv", {"clk_inv:Y", "dst_ff:CK"});
  session.addNet("n_clk2", {"clk2", "aux_ff:CK"});
  session.addNet("n_d_in", {"d_in", "src_ff:D", "aux_ff:D"});
  session.addNet("n_q_src", {"src_ff:Q", "data_buf:A"});
  session.addNet("n_d_dst", {"data_buf:Y", "dst_ff:D"});
  session.addNet("n_q_out", {"dst_ff:Q", "q_out"});
  session.addNet("n_q_aux", {"aux_ff:Q", "q_aux"});

  session.linkAndAnalyze(
      "create_clock -name clk1 -period 10.0 -waveform {0 5.0} [get_ports clk1]\n"
      "create_clock -name clk2 -period 8.0 -waveform {0 4.0} [get_ports clk2]\n"
      "create_generated_clock -name clk1_inv_g -source [get_pins clk_inv/A] -divide_by 1 -invert [get_pins clk_inv/Y]\n"
      "set_propagated_clock [all_clocks]\n"
      "set_input_delay 0.5 -clock clk1 [get_ports d_in]\n"
      "set_output_delay 0.5 -clock clk1_inv_g [get_ports q_out]\n"
      "set_output_delay 0.5 -clock clk2 [get_ports q_aux]\n");

  const auto& gclk = session.db().sdc().get_clock_map().at("clk1_inv_g");
  require(gclk.get_master_clock_name() == "clk1", "STA-03a: implicit master must resolve to clk1");
  requireNear(gclk.get_rise_edge(), 5.0, "STA-03a: inverted rise edge must be T/2 = 5.0");
  requireNear(gclk.get_fall_edge(), 10.0, "STA-03a: inverted fall edge must be T = 10.0");

  auto s2d_max = session.findPath(AnalysisType::kMax, "src_ff", "dst_ff");
  require(s2d_max.has_value(), "STA-03a: missing src_ff -> dst_ff setup path");
  requireNear(s2d_max->arrival, 0.53, "STA-03a src_ff->dst_ff max arrival");
  requireNear(s2d_max->required, 4.90, "STA-03a src_ff->dst_ff max required");
  requireNear(s2d_max->slack, 4.37, "STA-03a src_ff->dst_ff max slack");

  auto d2o_max = session.findPath(AnalysisType::kMax, "dst_ff", "q_out");
  require(d2o_max.has_value(), "STA-03a: missing dst_ff -> q_out setup path");
  requireNear(d2o_max->arrival, 5.45, "STA-03a dst_ff->q_out max arrival");
  requireNear(d2o_max->required, 14.60, "STA-03a dst_ff->q_out max required");
  requireNear(d2o_max->slack, 9.15, "STA-03a dst_ff->q_out max slack");
}

// STA-03b: Multi-clock implicit master with -edges {2 4 6} through inverting clock tree AND chained div2 -> div4.
void testGeneratedClockImplicitMasterDividerAndChain()
{
  NetlistSession session;
  session.addPort("clk1", PinDirection::kInput);
  session.addPort("clk2", PinDirection::kInput);
  session.addPort("d_in", PinDirection::kInput);
  session.addPort("q_out", PinDirection::kOutput);
  session.addPort("q_div4", PinDirection::kOutput);

  session.addInstance("clk_inv", "INV");
  session.addInstance("div_ff", "DFF");
  session.addInstance("div_buf", "BUF");
  session.addInstance("div4_ff", "DFF");
  session.addInstance("fb_inv", "INV");
  session.addInstance("src_ff", "DFF");
  session.addInstance("data_buf", "BUF");
  session.addInstance("dst_ff", "DFF");
  session.addInstance("aux_ff", "DFF");

  session.addNet("n_clk1", {"clk1", "clk_inv:A", "src_ff:CK"});
  session.addNet("n_clk1_inv", {"clk_inv:Y", "div_ff:CK"});
  session.addNet("n_clk2", {"clk2", "aux_ff:CK"});
  session.addNet("n_clk_div", {"div_ff:Q", "div_buf:A", "fb_inv:A"});
  session.addNet("n_clk_div_buf", {"div_buf:Y", "dst_ff:CK", "div4_ff:CK"});
  session.addNet("n_clk_div4", {"div4_ff:Q", "q_div4"});
  session.addNet("n_fb", {"fb_inv:Y", "div_ff:D"});
  session.addNet("n_d_in", {"d_in", "src_ff:D", "aux_ff:D", "div4_ff:D"});
  session.addNet("n_q_src", {"src_ff:Q", "data_buf:A"});
  session.addNet("n_d_dst", {"data_buf:Y", "dst_ff:D"});
  session.addNet("n_q_out", {"dst_ff:Q", "q_out"});

  session.linkAndAnalyze(
      "create_clock -name clk1 -period 10.0 -waveform {0 5.0} [get_ports clk1]\n"
      "create_clock -name clk2 -period 8.0 -waveform {0 4.0} [get_ports clk2]\n"
      "create_generated_clock -name clk_div2 -source [get_pins div_ff/CK] -edges {2 4 6} [get_pins div_ff/Q]\n"
      "create_generated_clock -name clk_div4 -source [get_pins div4_ff/CK] -divide_by 2 [get_pins div4_ff/Q]\n"
      "set_propagated_clock [all_clocks]\n"
      "set_input_delay 0.5 -clock clk1 [get_ports d_in]\n"
      "set_output_delay 0.5 -clock clk_div2 [get_ports q_out]\n");

  const auto& div2 = session.db().sdc().get_clock_map().at("clk_div2");
  require(div2.get_master_clock_name() == "clk1", "STA-03b: clk_div2 implicit master must be clk1");
  requireNear(div2.get_period(), 20.0, "STA-03b: clk_div2 period");
  requireNear(div2.get_rise_edge(), 5.0, "STA-03b: clk_div2 rise edge");
  requireNear(div2.get_fall_edge(), 15.0, "STA-03b: clk_div2 fall edge");

  const auto& div4 = session.db().sdc().get_clock_map().at("clk_div4");
  require(div4.get_master_clock_name() == "clk_div2", "STA-03b: chained clk_div4 implicit master must be clk_div2");
  requireNear(div4.get_period(), 40.0, "STA-03b: clk_div4 period");

  auto s2d_max = session.findPath(AnalysisType::kMax, "src_ff", "dst_ff");
  require(s2d_max.has_value(), "STA-03b: missing src_ff -> dst_ff setup path");
  requireNear(s2d_max->arrival, 0.53, "STA-03b src_ff->dst_ff max arrival");
  requireNear(s2d_max->required, 5.35, "STA-03b src_ff->dst_ff max required");
  requireNear(s2d_max->slack, 4.82, "STA-03b src_ff->dst_ff max slack");

  auto d2o_max = session.findPath(AnalysisType::kMax, "dst_ff", "q_out");
  require(d2o_max.has_value(), "STA-03b: missing dst_ff -> q_out setup path");
  requireNear(d2o_max->arrival, 5.90, "STA-03b dst_ff->q_out max arrival");
  requireNear(d2o_max->required, 24.90, "STA-03b dst_ff->q_out max required");
  requireNear(d2o_max->slack, 19.00, "STA-03b dst_ff->q_out max slack");
}

// STA-03c: Ambiguous multi-master implicit create_generated_clock must be rejected cleanly.
void testGeneratedClockAmbiguousImplicitMasterRejected()
{
  NetlistSession session;
  session.addPort("clk1", PinDirection::kInput);
  session.addPort("clk2", PinDirection::kInput);
  session.addPort("q_out", PinDirection::kOutput);

  session.addInstance("clk_mux", "MUX2");
  session.addInstance("div_ff", "DFF");
  session.addNet("n_clk1", {"clk1", "clk_mux:A"});
  session.addNet("n_clk2", {"clk2", "clk_mux:B"});
  session.addNet("n_mux", {"clk_mux:Y", "div_ff:CK"});
  session.addNet("n_q", {"div_ff:Q", "q_out"});

  LinkNetwork(session.db().network(), session.db().liberty(), false).link();
  require(SdcCommand::getInst().evalString(
              "create_clock -name clk1 -period 10.0 [get_ports clk1]\n"
              "create_clock -name clk2 -period 8.0 [get_ports clk2]\n")
              == TCL_OK,
          "STA-03c: base clocks failed");
  require(SdcCommand::getInst().evalString(
              "create_generated_clock -name clk_ambig -source [get_pins div_ff/CK] -divide_by 2 [get_pins div_ff/Q]")
              == TCL_ERROR,
          "STA-03c: ambiguous implicit master clock was unexpectedly accepted");
}

}  // namespace

int main()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  Logger::initInst();
  try {
    testDualPortSramMultiClock(true);
    testDualPortSramMultiClock(false);
    testUnbufferedDividerClockArc();
    testGeneratedClockImplicitMasterHalfCycleInvert();
    testGeneratedClockImplicitMasterDividerAndChain();
    testGeneratedClockAmbiguousImplicitMasterRejected();
  } catch (const std::exception& error) {
    std::cerr << "signoff_fixes_test failed: " << error.what() << "\n";
    Logger::destroyInst();
    return EXIT_FAILURE;
  }
  Logger::destroyInst();
  std::cout << "PASS: ista_signoff_fixes\n";
  return EXIT_SUCCESS;
}
