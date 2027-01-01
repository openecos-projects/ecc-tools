// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "ClockPropagator.hpp"
#include "DataManager.hpp"
#include "DataPropagator.hpp"
#include "DelayCalculator.hpp"
#include "GraphBuilder.hpp"
#include "Lib.hh"
#include "Logger.hpp"
#include "PathAnalyzer.hpp"
#include "PathChecker.hpp"
#include "ReadLiberty.hpp"
#include "RequiredPropagator.hpp"
#include "SdcCommand.hpp"
#include "SdfWriter.hpp"
#include "idm.h"
#include "network/LinkNetwork.hpp"

using namespace ista;
namespace {
using ista::TransType;

void require(bool value, const std::string& message)
{
  if (!value)
    throw std::runtime_error(message);
}

std::filesystem::path fixture(const std::string& mode, double temperature = 25.)
{
  auto file = std::filesystem::temp_directory_path() / ("ista-" + std::to_string(getpid()) + "-" + mode + ".lib");
  std::ofstream out(file);
  const bool early = mode == "min";
  out << "library(" << mode << ") { delay_model:table_lookup; time_unit:\"1ns\"; voltage_unit:\"1V\";"
      << "capacitive_load_unit(1,pf); nom_voltage:1.2; nom_process:1; nom_temperature:" << temperature << ";"
      << "cell(macro) { area:1; pin(CLK){direction:input; clock:true;} pin(A){direction:input; capacitance:" << (early ? .03 : .01) << ";"
      << "timing(){related_pin:\"CLK\"; timing_type:setup_rising; rise_constraint(scalar){values(\"" << (early ? .1 : .3)
      << "\");} fall_constraint(scalar){values(\"" << (early ? .1 : .3) << "\");}}"
      << "timing(){related_pin:\"CLK\"; timing_type:hold_rising; rise_constraint(scalar){values(\"" << (early ? .4 : .1)
      << "\");} fall_constraint(scalar){values(\"" << (early ? .4 : .1) << "\");}}}"
      << "pin(Y){direction:output; function:\"A\"; timing(){related_pin:\"A\"; timing_type:combinational; timing_sense:positive_unate;"
      << "cell_rise(scalar){values(\"" << (early ? .9 : .2) << "\");} cell_fall(scalar){values(\"" << (early ? .9 : .2)
      << "\");} rise_transition(scalar){values(\"0.1\");} fall_transition(scalar){values(\"0.1\");}}}}}";
  return file;
}

void checkPartialDelayCoverage(Database& db, bool same_output)
{
  auto write = [same_output](bool early) {
    const std::string name = early ? "partial_min" : "partial_max";
    auto path = std::filesystem::temp_directory_path() / ("ista-" + std::to_string(getpid()) + "-" + name + ".lib");
    std::ofstream out(path);
    out << "library(" << name << R"LIB() { delay_model:table_lookup; time_unit:"1ns"; voltage_unit:"1V"; capacitive_load_unit(1,pf);
      cell(macro) { pin(A){direction:input;} pin(B){direction:input;}
        pin(Y){direction:output; function:")LIB" << (same_output ? "A & B" : "B") << R"(";)";
    if (same_output)
      out << R"(timing(){related_pin:"A"; timing_type:combinational; timing_sense:positive_unate;
          cell_rise(scalar){values(")" << (early ? "0.3" : "0.5") << R"(");}})";
    out << R"LIB(timing(){related_pin:"B"; timing_type:combinational; timing_sense:positive_unate;
          rise_transition(scalar){values("0.1");} fall_transition(scalar){values("0.1");})LIB";
    if (!early)
      out << R"(cell_rise(scalar){values("0.2");} cell_fall(scalar){values("0.2");})";
    out << R"(}} pin(Z){direction:output; function:"A"; timing(){related_pin:"A"; timing_type:combinational;
          cell_rise(scalar){values(")" << (early ? "0.4" : "0.6") << R"(");}}}}})";
    return path;
  };
  const auto late = write(false), early = write(true);
  require(dmInst->readLib({late.string(), early.string()}), "partial coverage fixture parse failed");
  ReadLiberty(db.liberty(), db.network()).read({early.string()});
  std::filesystem::remove(late);
  std::filesystem::remove(early);
  auto& arcs = db.liberty().get_cell_map().at("macro").get_cell_arc_list();
  unsigned shared_y = 0, late_y = 0, early_y = 0, late_z = 0, early_z = 0;
  std::string pin = "u:Y";
  for (auto& arc : arcs) {
    if (arc.get_sink_port() == "Y" && arc.get_source_port() == "A") {
      late_y += arc.analysisType() == AnalysisType::kMax;
      early_y += arc.analysisType() == AnalysisType::kMin;
      if (arc.supportsAnalysis(AnalysisType::kMin)) {
        const auto delay = STADC.cellDelay(pin, arc, AnalysisType::kMin, TransType::kRise, TransType::kRise, .1);
        require(delay && std::abs(delay->get_delay() - .3) < 1e-9, "A -> Y must use its 0.3 ns early delay");
      }
    } else if (arc.get_sink_port() == "Y") {
      ++shared_y;
      require(arc.analysisType() == AnalysisType::kNone, "transition-only min B -> Y displaced the shared delay");
      const auto delay = STADC.cellDelay(pin, arc, AnalysisType::kMin, TransType::kRise, TransType::kRise, .1);
      require(delay && std::abs(delay->get_delay() - .2) < 1e-9, "B -> Y lost its inherited 0.2 ns early delay");
    } else if (arc.get_sink_port() == "Z") {
      late_z += arc.analysisType() == AnalysisType::kMax;
      early_z += arc.analysisType() == AnalysisType::kMin;
    }
  }
  require(shared_y == 1 && late_z == 1 && early_z == 1, "partial library must share B -> Y and split A -> Z");
  require(late_y == same_output && early_y == same_output, "A -> Y must have separate late and early delays when present");
}

void checkClockRoleChanges(Database& db)
{
  auto write = [](bool early) {
    const std::string name = early ? "roles_min" : "roles_max";
    auto path = std::filesystem::temp_directory_path() / ("ista-" + std::to_string(getpid()) + "-" + name + ".lib");
    std::ofstream out(path);
    out << "library(" << name << R"LIB() { delay_model:table_lookup; time_unit:"1ns"; voltage_unit:"1V"; capacitive_load_unit(1,pf);
      cell(macro) { pin(CLK){direction:input; clock:true;} pin(A){direction:input;})LIB";
    for (const std::string sink : {"Y", "Z"}) {
      const bool launch = (sink == "Z") == early;
      out << "pin(" << sink << "){direction:output; timing(){"
          << (launch ? R"(related_pin:"CLK"; timing_type:rising_edge;)" : R"(related_pin:"A"; timing_type:combinational;)")
          << R"(cell_rise(scalar){values("0.1");}}})";
    }
    out << "}}";
    return path;
  };
  const auto late = write(false), early = write(true);
  require(dmInst->readLib({late.string(), early.string()}), "clock role fixture parse failed");
  ReadLiberty(db.liberty(), db.network()).read({early.string()});
  std::filesystem::remove(late);
  std::filesystem::remove(early);
  const auto& arcs = db.liberty().get_cell_map().at("macro").get_cell_arc_list();
  require(arcs.size() == 4, "both outputs must keep their late and early arcs");
  for (const auto& arc : arcs) {
    const bool early_role = (arc.get_sink_port() == "Z") == arc.get_is_clock_arc();
    require(arc.analysisType() == (early_role ? AnalysisType::kMin : AnalysisType::kMax),
            "inherited source survived a clock/data role change on " + arc.get_sink_port());
  }
}

void checkMetadata(Database& db)
{
  struct Model
  {
    std::string cell;
    std::string output = R"(function:"A";)";
    std::string timing = "combinational";
    std::string input;
  };
  auto write = [](const std::string& name, const Model& model) {
    auto path = std::filesystem::temp_directory_path() / ("ista-" + std::to_string(getpid()) + "-" + name + ".lib");
    std::ofstream out(path);
    out << "library(" << name << R"LIB() { delay_model:table_lookup; time_unit:"1ns"; voltage_unit:"1V"; capacitive_load_unit(1,pf);
      cell(macro) { )LIB" << model.cell << " pin(CLK){direction:input; clock:true;} pin(A){direction:input;" << model.input
        << "} pin(Y){direction:output;" << model.output << R"( timing(){related_pin:"A"; timing_type:)" << model.timing
        << R"(; cell_rise(scalar){values("0.1");} cell_fall(scalar){values("0.1");}}}}})";
    return path;
  };
  auto pair = [&](const std::string& name, const Model& max_model, const Model& min_model, bool compatible = false) {
    const auto late = write(name + "_max", max_model), early = write(name + "_min", min_model);
    require(dmInst->readLib({late.string(), early.string()}), "cannot parse " + name);
    bool rejected = false;
    try {
      ReadLiberty(db.liberty(), db.network()).read({early.string()});
    } catch (const std::invalid_argument& error) {
      require(std::string(error.what()).find("Incompatible min/max Liberty models for cell 'macro'") != std::string::npos, error.what());
      rejected = true;
    }
    std::filesystem::remove(late);
    std::filesystem::remove(early);
    require(rejected != compatible, "incorrect min/max compatibility for " + name);
  };
  const Model tristate{.output = R"(function:"A"; three_state:"!CLK";)"};
  const Model ff{R"(ff(IQ,IQN){clocked_on:"CLK"; next_state:"A";})"};
  const Model latch{R"(latch(IQ,IQN){enable:"CLK"; data_in:"A";})"};
  pair("same_ff", ff, ff, true);
  pair("add_three_state", {}, tristate);
  const Model arc_only{.output = R"(function:"A"; timing(){related_pin:"CLK"; timing_type:three_state_enable;})"};
  pair("add_three_state_arc", {}, arc_only);
  pair("add_timed_three_state_arc", {}, {.timing = "three_state_disable"});
  pair("same_three_state_arc", arc_only, arc_only, true);
  const auto& arcs = db.liberty().get_cell_map().at("macro").get_cell_arc_list();
  require(std::ranges::any_of(arcs, [](const auto& arc) { return arc.analysisType() == AnalysisType::kMin && arc.isThreeStateArc(); }),
          "matching tableless early three-state arc was discarded");
  pair("change_three_state", tristate, {.output = R"(function:"A"; three_state:"!A";)"});
  pair("change_function", {}, {.output = R"(function:"!A";)"});
  pair("macro_flag", {}, {"is_macro_cell:true;"});
  pair("clock_gate", {}, {"clock_gating_integrated_cell:latch_posedge;"});
  pair("state_table", {}, {R"(statetable("CLK A","IQ"){table:"R L : - : L, R H : - : H, ~R - : - : N";})"});
  pair("add_ff", {}, ff);
  pair("add_latch", {}, latch);
  pair("ff_to_latch", ff, latch);
  pair("ff_data", ff, {R"(ff(IQ,IQN){clocked_on:"CLK"; next_state:"!A";})"});
  pair("latch_enable", latch, {R"(latch(IQ,IQN){enable:"!CLK"; data_in:"A";})"});
  pair("state_variables", ff, {R"(ff(Q,QN){clocked_on:"CLK"; next_state:"A";})"});
  pair("raw_attribute", ff, {R"(ff(IQ,IQN){clocked_on:"CLK"; next_state:"A"; clear_preset_var1:L;})"});
  pair("inferred_clock", {}, {.timing = "rising_edge"});
  pair("sequential_check", {}, {.input = R"(timing(){related_pin:"CLK"; timing_type:setup_rising; rise_constraint(scalar){values("0.1");}})"});
}

void design(Database& db, bool multi_check = false, bool conditional = false)
{
  db.network().setName("paired_model");
  auto& instance = db.network().instances()["u"];
  instance.set_instance_name("u");
  instance.set_cell_name("macro");
  std::vector<std::string> members{"CLK", "A", "Y"};
  if (conditional) members.emplace_back("SE");
  for (const auto& member : members) {
    const std::string term = multi_check && member == "CLK" ? "CK" : multi_check && member == "A" ? "D" : member;
    const auto full = "u:" + term;
    auto& net = db.network().nets()[member];
    net.set_net_name(member);
    net.set_pin_name_list({member, full});
    for (const auto& name : {member, full}) {
      auto& pin = db.network().pins()[name];
      pin.set_full_name(db.strings(), name);
      pin.set_pin_name(db.strings(), name == member ? member : term);
      pin.set_is_port(name == member);
      pin.set_instance_name(db.strings(), name == member ? "" : "u");
      pin.set_direction(member == "Y" ? PinDirection::kOutput : PinDirection::kInput);
      pin.set_net_name(db.strings(), member);
    }
    instance.get_pin_name_list().push_back(full);
  }
  if (multi_check) {
    auto& ck2 = db.network().pins()["u:CK2"];
    ck2 = db.network().pins().at("u:CK");
    ck2.set_full_name(db.strings(), "u:CK2");
    ck2.set_pin_name(db.strings(), "CK2");
    db.network().nets().at("CLK").get_pin_name_list().push_back("u:CK2");
    instance.get_pin_name_list().push_back("u:CK2");
  }
}

void checkModel(Database& db)
{
  auto& cell = db.liberty().get_cell_map().at("macro");
  auto& arcs = cell.get_cell_arc_list();
  require(arcs.size() == 2, "paired delay families were overwritten");
  std::string pin = "u:Y";
  for (auto mode : {AnalysisType::kMax, AnalysisType::kMin}) {
    unsigned active = 0;
    for (auto& arc : arcs) {
      const auto delay = STADC.cellDelay(pin, arc, mode, TransType::kRise, TransType::kRise, .1);
      if (!delay)
        continue;
      ++active;
      require(std::abs(delay->get_delay() - (mode == AnalysisType::kMax ? .2 : .9)) < 1e-9,
              "model selection used numerical extrema, not explicit analysis type");
    }
    require(active == 1, "wrong number of active analysis families");
  }
  require(cell.get_check_arc_list().size() == 2, "setup/hold checks lost or duplicated");
  for (auto& check : cell.get_check_arc_list()) {
    const bool hold = check.get_check_type() == TimingCheckType::kHold;
    const auto value = STADC.checkDelay(check, hold ? AnalysisType::kMin : AnalysisType::kMax, TransType::kRise, TransType::kRise, .1, .1);
    require(std::abs(value - (hold ? .4 : .3)) < 1e-9, "setup/hold selected the wrong model");
  }
  require(std::abs(cell.get_port_map().at("A").get_trans_capacitance_map().at(AnalysisType::kMin).at(TransType::kRise) - .03) < 1e-9,
          "min capacitance did not use the early model");
}

void analyze(Database& db)
{
  for (const auto* command : {"create_clock -name clk -period 10 [get_ports CLK]", "set_propagated_clock [all_clocks]",
                              "set_input_delay -clock clk 1 [get_ports A]", "set_output_delay -clock clk 2 [get_ports Y]"})
    require(SdcCommand::getInst().evalString(command) == TCL_OK, command);
  GraphBuilder(db).build();
  STADC.initialize(db.graph());
  ClockPropagator(db, STADC).propagate();
  DataPropagator(db, STADC).propagate();
  PathChecker check(db, STADC);
  RequiredPropagator(db, check).propagate();
  PathAnalyzer(db, check).analyze();
}

void checkTransitionCoverage(Database& db)
{
  auto write = [](bool early) {
    const std::string name = early ? "coverage_min" : "coverage_max";
    auto path = std::filesystem::temp_directory_path() / ("ista-" + std::to_string(getpid()) + "-" + name + ".lib");
    std::ofstream out(path);
    out << "library(" << name << R"LIB() { delay_model:table_lookup; time_unit:"1ns"; voltage_unit:"1V"; capacitive_load_unit(1,pf);
      cell(dual_edge) { pin(CK){direction:input; clock:true;} pin(Q){direction:output;
        timing(){related_pin:"CK"; timing_type:rising_edge; timing_sense:non_unate;
          cell_rise(scalar){values(")LIB" << (early ? .9 : .1) << R"(");} cell_fall(scalar){values("0.2");}})";
    if (!early)
      out << R"(timing(){related_pin:"CK"; timing_type:falling_edge; timing_sense:non_unate;
          cell_rise(scalar){values("0.3");} cell_fall(scalar){values("0.4");}})";
    out << R"LIB(}}
      cell(dual_sense) { pin(A){direction:input;} pin(Y){direction:output;
        timing(){related_pin:"A"; timing_type:combinational; timing_sense:positive_unate;
          cell_rise(scalar){values(")LIB" << (early ? .9 : .1) << R"(");} cell_fall(scalar){values("0.2");}})";
    if (!early)
      out << R"(timing(){related_pin:"A"; timing_type:combinational; timing_sense:negative_unate;
          cell_rise(scalar){values("0.3");} cell_fall(scalar){values("0.4");}})";
    out << R"LIB(}}
      cell(dual_enable) { pin(EN){direction:input;} pin(Y){direction:output; three_state:"!EN";
        timing(){related_pin:"EN"; timing_type:three_state_enable; timing_sense:positive_unate;
          cell_rise(scalar){values(")LIB" << (early ? .9 : .1) << R"(");} cell_fall(scalar){values("0.2");}})";
    if (!early)
      out << R"(timing(){related_pin:"EN"; timing_type:three_state_enable; timing_sense:negative_unate;
          cell_rise(scalar){values("0.3");} cell_fall(scalar){values("0.4");}})";
    out << R"LIB(}}
      cell(macro) { ff(IQ,IQN){clocked_on:"CK"; next_state:"D";}
        pin(CK){direction:input; clock:true;} pin(CK2){direction:input; clock:true;}
        pin(D){direction:input;
          timing(){related_pin:"CK"; timing_type:hold_rising; rise_constraint(scalar){values(")LIB" << (early ? .7 : .1) << R"(");})";
    if (!early)
      out << R"LIB(fall_constraint(scalar){values("0.6");}}
          timing(){related_pin:"CK"; timing_type:hold_falling;
            rise_constraint(scalar){values("0.2");} fall_constraint(scalar){values("0.21");}}
          timing(){related_pin:"CK2"; timing_type:hold_rising;
            rise_constraint(scalar){values("0.3");} fall_constraint(scalar){values("0.31");}}
          timing(){related_pin:"CK"; timing_type:removal_rising;
            rise_constraint(scalar){values("0.4");} fall_constraint(scalar){values("0.41");})LIB";
    out << R"(}} pin(Y){direction:output; function:"IQ";}}})";
    return path;
  };
  STADC.clear();
  db = Database{};
  design(db, true);
  const auto late = write(false), early = write(true);
  require(dmInst->readLib({late.string(), early.string()}), "parse transition coverage models");
  ReadLiberty(db.liberty(), db.network()).read({early.string()});
  std::filesystem::remove(late);
  std::filesystem::remove(early);
  for (const std::string name : {"dual_edge", "dual_sense", "dual_enable"}) {
    auto& cell = db.liberty().get_cell_map().at(name);
    require(!cell.get_has_min_corner(), "partial edge or sense cannot establish a min corner");
    // Some databases group both trigger edges into one family.
    TimingCellArc grouped;
    grouped.set_is_clock_arc(name == "dual_edge");
    for (const auto& arc : cell.get_cell_arc_list())
      for (const auto& variant : arc.get_timing_arc_list())
        grouped.get_timing_arc_list().push_back(variant);
    for (auto input : {TransType::kRise, TransType::kFall}) {
      for (auto output : {TransType::kRise, TransType::kFall}) {
        const bool second = name == "dual_sense" ? input != output : input == TransType::kFall;
        const double expected = (second ? .3 : .1) + (output == TransType::kFall ? .1 : 0.);
        unsigned active = 0;
        for (auto& arc : cell.get_cell_arc_list()) {
          require(arc.analysisType() == AnalysisType::kNone, "incomplete min delay split a shared family");
          const auto delay = STADC.cellDelay(name == "dual_edge" ? "u:Q" : "u:Y", arc, AnalysisType::kMin, input, output, .1);
          if (!delay) continue;
          ++active;
          require(std::abs(delay->get_delay() - expected) < 1e-9, "wrong inherited edge or sense delay");
        }
        require(active == 1, "missing or duplicated inherited transition");
        const auto delay = STADC.cellDelay("u:Y", grouped, AnalysisType::kMin, input, output, .1);
        require(delay && std::abs(delay->get_delay() - expected) < 1e-9, "grouped variants selected the wrong transition");
      }
    }
  }
  LinkNetwork(db.network(), db.liberty()).link();
  analyze(db);
  PathChecker checker(db, STADC);
  const auto states = db.graph().points().at("u:D").get_path_state_map().at(AnalysisType::kMin).at(PathSourceType::kInput);
  for (auto tr : {TransType::kRise, TransType::kFall}) {
    const bool rise = tr == TransType::kRise;
    require(!states.at(tr).empty(), "missing propagated data transition");
    const auto& path = states.at(tr).begin()->second;
    const auto checks = checker.checkPathCandidates(path, "u:D", AnalysisType::kMin);
    require(checks.size() == 4, "incomplete hold override lost another capture check");
    auto verify = [&](TimingCheckType type, const std::string& pin, TransType edge, double value) {
      require(std::ranges::any_of(checks, [&](const auto& end) {
        const auto& check = end.check();
        return check.type == type && check.capture_pin == pin && check.capture_pin_transition == edge
               && std::isfinite(end.slack()) && std::abs(check.check_time - value) < 1e-9;
      }), "missing or incorrect hold/removal check at " + pin);
    };
    verify(TimingCheckType::kHold, "u:CK", TransType::kRise, rise ? .7 : .6);
    verify(TimingCheckType::kHold, "u:CK", TransType::kFall, rise ? .2 : .21);
    verify(TimingCheckType::kHold, "u:CK2", TransType::kRise, rise ? .3 : .31);
    verify(TimingCheckType::kRemoval, "u:CK", TransType::kRise, rise ? .4 : .41);
    const auto worst = checker.checkPath(path, "u:D", AnalysisType::kMin);
    require(worst && std::abs(worst->slack() - (rise ? .3 : .4)) < 1e-9, "wrong partial hold slack");
  }
}

void checkConditionalCoverage(Database& db)
{
  auto write = [](bool early) {
    const std::string name = early ? "conditional_min" : "conditional_max";
    auto path = std::filesystem::temp_directory_path() / ("ista-" + std::to_string(getpid()) + "-" + name + ".lib");
    std::ofstream out(path);
    out << "library(" << name << R"LIB() { delay_model:table_lookup; time_unit:"1ns"; voltage_unit:"1V"; capacitive_load_unit(1,pf);
      cell(cross) { pin(CK){direction:input; clock:true;} pin(D){direction:input;} pin(Q){direction:output;
        timing(){)LIB";
    if (early)
      out << R"(related_pin:"D"; timing_type:combinational; cell_rise(scalar){values("0.9");})";
    else
      out << R"(related_pin:"CK"; timing_type:rising_edge; cell_rise(scalar){values("0.1");} cell_fall(scalar){values("0.2");})";
    out << R"LIB(}}}
      cell(cross_when) { pin(CK){direction:input; clock:true;} pin(D){direction:input;} pin(SE){direction:input;}
        pin(Q){direction:output; timing(){)LIB";
    if (early)
      out << R"(related_pin:"CK"; timing_type:rising_edge; when:"SE";)";
    else
      out << R"(related_pin:"D"; timing_type:combinational;)";
    out << R"LIB(cell_rise(scalar){values("0.1");} cell_fall(scalar){values("0.2");}}}}
      cell(macro) { ff(IQ,IQN){clocked_on:"CK"; next_state:"D";}
        pin(CK){direction:input; clock:true;} pin(CK2){direction:input; clock:true;} pin(SE){direction:input;}
        pin(D){direction:input;
          timing(){related_pin:"CK"; timing_type:hold_rising; when:"SE";
            rise_constraint(scalar){values(")LIB" << (early ? .7 : .1) << R"(");})";
    if (!early)
      out << R"LIB(fall_constraint(scalar){values("0.6");}}
          timing(){related_pin:"CK"; timing_type:hold_rising; when:"!SE";
            rise_constraint(scalar){values("0.3");} fall_constraint(scalar){values("0.4");})LIB";
    out << R"LIB(}} pin(Y){direction:output; function:"IQ";
          timing(){related_pin:"CK"; timing_type:rising_edge; when:"SE";
            cell_rise(scalar){values(")LIB" << (early ? .9 : .2) << R"(");} cell_fall(scalar){values("0.2");}})";
    if (!early)
      out << R"(timing(){related_pin:"CK"; timing_type:rising_edge; when:"!SE";
            cell_rise(scalar){values("0.5");} cell_fall(scalar){values("0.5");}})";
    out << "}}}";
    return path;
  };
  const auto late = write(false), early = write(true);
  require(dmInst->readLib({late.string(), early.string()}), "parse conditional min models");
  for (bool se : {false, true}) {
    STADC.clear();
    db = Database{};
    design(db, true, true);
    ReadLiberty(db.liberty(), db.network()).read({early.string()});
    LinkNetwork(db.network(), db.liberty()).link();
    const auto command = se ? "set_case_analysis 1 [get_ports SE]" : "set_case_analysis 0 [get_ports SE]";
    require(SdcCommand::getInst().evalString(command) == TCL_OK, command);
    analyze(db);
    auto& cross = db.liberty().get_cell_map().at("cross").get_cell_arc_list();
    require(cross.size() == 1 && cross.front().get_source_port() == "CK" && cross.front().analysisType() == AnalysisType::kNone,
            "rise-only D -> Q displaced CK -> Q");
    const auto fall = STADC.cellDelay("u:Q", cross.front(), AnalysisType::kMin, TransType::kRise, TransType::kFall, .1);
    require(fall && std::abs(fall->get_delay() - .2) < 1e-9, "inherited falling Q delay missing");
    const auto& reverse = db.liberty().get_cell_map().at("cross_when").get_cell_arc_list();
    require(reverse.size() == 1 && reverse.front().get_source_port() == "D" && reverse.front().analysisType() == AnalysisType::kNone,
            "conditional CK -> Q displaced unconditional D -> Q");
    require(db.graph().simValues().value("u:SE") == (se ? TimingCaseValue::kOne : TimingCaseValue::kZero), "SE case not propagated");
    unsigned active = 0;
    for (auto& arc : db.liberty().get_cell_map().at("macro").get_cell_arc_list()) {
      const auto value = STADC.cellDelay("u:Y", arc, AnalysisType::kMin, TransType::kRise, TransType::kRise, .1);
      if (!value) continue;
      ++active;
      require(std::abs(value->get_delay() - (se ? .2 : .5)) < 1e-9, "incomplete conditional override displaced launch");
    }
    require(active == 1, "wrong conditional launch count");
    PathChecker checker(db, STADC);
    const auto& states = db.graph().points().at("u:D").get_path_state_map().at(AnalysisType::kMin).at(PathSourceType::kInput);
    for (auto tr : {TransType::kRise, TransType::kFall}) {
      const double expected = se ? (tr == TransType::kRise ? .7 : .6) : (tr == TransType::kRise ? .3 : .4);
      require(!states.at(tr).empty(), "conditional data path missing");
      const auto end = checker.checkPath(states.at(tr).begin()->second, "u:D", AnalysisType::kMin);
      require(end && std::abs(end->check().check_time - expected) < 1e-9, "wrong conditional hold check");
    }
  }
  std::filesystem::remove(late);
  std::filesystem::remove(early);
}

void propagation(Database& db)
{
  analyze(db);
  unsigned late = 0, early = 0;
  for (auto& group : db.pathGroups())
    for (auto& [endpoint, paths] : group.endpointPaths())
      for (auto& path : paths) {
        if (path.get_start_point() != "A" || path.get_end_point() != "Y")
          continue;
        const bool is_max = path.get_analysis_type() == AnalysisType::kMax;
        is_max ? ++late : ++early;
        require(std::abs(path.get_point_list().back().get_arrival() - (is_max ? 1.2 : 1.9)) < 1e-9, "inactive family produced a false propagation path");
      }
  require(late > 0 && early > 0, "paired graph lost an analysis lane");
  std::ostringstream sdf;
  SdfWriter(db, STADM.getConfig()).write(sdf);
  const auto text = sdf.str();
  const auto iopath = text.find("(IOPATH A Y ");
  require(iopath != std::string::npos && text.find("(IOPATH A Y ", iopath + 1) == std::string::npos, "paired models emitted duplicate SDF IOPATHs");
  const auto line = text.substr(iopath, text.find('\n', iopath) - iopath);
  require(line.find("0.9") != std::string::npos && line.find("0.2") != std::string::npos, "SDF lost a paired-model delay");
}

void checkFallbackModels(Database& db)
{
  idb::LibArc tableless;
  const auto rise = idb::TransType::kRise;
  const auto min = idb::AnalysisMode::kMin;
  require(tableless.getDelayOrConstrainCheckNs(rise, 0., 0.) == 0. && tableless.getDelaySigma(min, rise, 0., 0.) == 0.
              && tableless.getSlewNs(rise, 0., 0.) == 0. && tableless.getSlewSigma(min, rise, 0., 0.) == 0.
              && !tableless.getOutputCurrent(rise, 0., 0.) && tableless.getDriveResistance() == 0.,
          "tableless Liberty lookups must return zero or null");
  enum class Model { kMax, kSetupOnly, kMinHold };
  auto write = [](Model model) {
    const bool late = model == Model::kMax;
    const std::string name = late ? "fallback_max" : model == Model::kSetupOnly ? "setup_only" : "min_hold";
    auto path = std::filesystem::temp_directory_path() / ("ista-" + std::to_string(getpid()) + "-" + name + ".lib");
    std::ofstream out(path);
    out << "library(" << name << R"LIB() { delay_model:table_lookup; time_unit:"1ns"; voltage_unit:"1V"; capacitive_load_unit(1,pf);
      cell(macro) {
        ff(IQ,IQN){clocked_on:"CLK"; next_state:"A";}
        pin(CLK){direction:input; clock:true;}
        pin(A){direction:input;
          timing(){related_pin:"CLK"; timing_type:setup_rising; rise_constraint(scalar){values("0.3");}}
)LIB";
    if (model != Model::kSetupOnly)
      out << R"(timing(){related_pin:"CLK"; timing_type:hold_rising; rise_constraint(scalar){values(")"
          << (late ? "0.1" : "0.4") << R"(");}})";
    out << R"LIB(}
        pin(Y){direction:output; function:"IQ"; timing(){related_pin:"CLK"; timing_type:rising_edge;
          rise_transition(scalar){values("0.1");})LIB";
    if (late)
      out << R"(cell_rise(scalar){values("0.2");})";
    out << R"LIB(}}}
      cell(two_outputs) { ff(IQ,IQN){clocked_on:"CK"; next_state:"D";}
        pin(CK){direction:input; clock:true;} pin(D){direction:input;}
        pin(Q){direction:output; function:"IQ"; timing(){)LIB";
    out << (late ? R"(related_pin:"CK"; timing_type:rising_edge;)" : R"(related_pin:"D"; timing_type:combinational;)");
    out << R"LIB(cell_rise(scalar){values("0.2");} cell_fall(scalar){values("0.3");}}}
        pin(QN){direction:output; function:"!IQ";)LIB";
    if (late)
      out << R"(timing(){related_pin:"CK"; timing_type:rising_edge; cell_rise(scalar){values("0.4");} cell_fall(scalar){values("0.5");}})";
    out << R"LIB(}}
      cell(cap_only) { pin(A){direction:input; capacitance:0.0;} }
      cell(empty) { pin(CK){direction:input; clock:true;}
        pin(D){direction:input;
          timing(){related_pin:"CK"; timing_type:setup_rising;}
          timing(){related_pin:"CK"; timing_type:hold_rising;}}
        pin(Q){direction:output;
          timing(){related_pin:"CK"; timing_type:rising_edge;}
          timing(){related_pin:"D"; timing_type:combinational;}}}
      cell(mixed) { pin(CK){direction:input; clock:true;}
        pin(D){direction:input; timing(){related_pin:"CK"; timing_type:hold_rising; rise_constraint(scalar){values("0.1");}}}
        pin(RN){direction:input; timing(){related_pin:"CK"; timing_type:removal_rising;
)LIB";
    if (late)
      out << R"(rise_constraint(scalar){values("0.5");})";
    out << R"LIB(}}}
      cell(buf) { pin(A){direction:input;}
        pin(Y){direction:output; function:"A"; timing(){related_pin:"A"; timing_type:combinational; timing_sense:positive_unate;
)LIB";
    if (late)
      out << R"(cell_rise(scalar){values("0.2");} cell_fall(scalar){values("0.3");})";
    else
      out << R"(cell_rise(scalar){values("0.9");})";
    out << R"LIB(}}}
      cell(lat) { latch(IQ,IQN){enable:"CK"; data_in:"D";}
        pin(CK){direction:input; clock:true;} pin(D){direction:input;}
        pin(Q){direction:output; function:"IQ";
          timing(){related_pin:"CK"; timing_type:rising_edge; cell_rise(scalar){values("0.1");}}
          timing(){related_pin:"D"; timing_type:combinational; timing_sense:positive_unate;
            rise_transition(scalar){values("0.1");} fall_transition(scalar){values("0.1");}
)LIB";
    if (late)
      out << R"(cell_rise(scalar){values("0.2");} cell_fall(scalar){values("0.3");})";
    out << "}}}}";
    return path;
  };
  const auto late = write(Model::kMax);
  for (auto mode : {Model::kSetupOnly, Model::kMinHold}) {
    STADC.clear();
    db = Database{};
    design(db);
    const auto early = write(mode);
    require(dmInst->readLib({late.string(), early.string()}), "fallback model parse failed");
    ReadLiberty(db.liberty(), db.network()).read({early.string()});
    std::filesystem::remove(early);
    auto& cells = db.liberty().get_cell_map();
    require(cells.at("cap_only").get_has_min_corner(), "explicit zero pin capacitance is min data");
    const auto& two = cells.at("two_outputs");
    require(!two.get_has_min_corner() && two.get_cell_arc_list().size() == 2, "unusable D -> Q activated min timing");
    for (const auto& arc : two.get_cell_arc_list())
      require(arc.get_source_port() == "CK" && arc.analysisType() == AnalysisType::kNone,
              "unusable D -> Q displaced an inherited launch");
    auto& mixed = cells.at("mixed");
    for (auto* checks : {&mixed.get_check_arc_list(), &mixed.get_sdf_check_arc_list()}) {
      require(checks->size() == 2 && std::ranges::any_of(*checks, [](const auto& arc) {
                return arc.get_data_port() == "RN" && arc.get_check_type() == TimingCheckType::kRemoval && arc.get_check_time() == .5;
              }), "min D hold and tableless RN removal must preserve the inherited RN check");
    }
    auto& empty = cells.at("empty");
    require(!empty.get_has_min_corner() && empty.get_cell_arc_list().size() == 2 && empty.get_check_arc_list().size() == 2,
            "tableless min arcs displaced inherited arcs");
    for (const auto& arc : empty.get_cell_arc_list())
      require(arc.get_delay() == 0. && arc.analysisType() == AnalysisType::kNone, "tableless delay must be inert");
    for (const auto& arc : empty.get_check_arc_list())
      require(arc.get_check_time() == 0., "tableless check must be inert");

    for (const std::string name : {"buf", "lat"}) {
      auto& arcs = cells.at(name).get_cell_arc_list();
      const bool latch = name == "lat";
      require(arcs.size() == (latch ? 3 : 1), "only latch CK -> Q should split by corner");
      std::string pin = latch ? "u:Q" : "u:Y";
      for (auto& arc : arcs) {
        if (arc.get_is_clock_arc())
          continue;
        require(arc.analysisType() == AnalysisType::kNone && arc.get_is_latch_data_arc() == latch, "missing shared data arc");
        for (auto edge : {TransType::kRise, TransType::kFall}) {
          const auto delay = STADC.cellDelay(pin, arc, AnalysisType::kMin, edge, edge, .1);
          require(delay && std::abs(delay->get_delay() - (edge == TransType::kRise ? .2 : .3)) < 1e-9, "lost inherited data delay");
        }
      }
    }
    auto& ff = cells.at("macro");
    require(ff.get_cell_arc_list().size() == 1 && ff.get_cell_arc_list().front().analysisType() == AnalysisType::kNone,
            "transition-only min launch displaced the max delay");
    require(ff.get_has_min_corner() == (mode == Model::kMinHold), "incorrect min availability after filtering launch delays");
    LinkNetwork(db.network(), db.liberty()).link();
    analyze(db);
    bool found = false;
    for (auto& group : db.pathGroups())
      for (auto& [endpoint, paths] : group.endpointPaths())
        for (auto& path : paths)
          if (path.get_end_point() == "u:A" && path.get_analysis_type() == AnalysisType::kMin && path.get_trans_type() == TransType::kRise) {
            found = true;
            require(std::abs(path.get_slack() - (mode == Model::kMinHold ? .6 : .9)) < 1e-9, "incorrect FF hold slack");
          }
    require(found, "missing inherited FF hold endpoint");
  }
  std::filesystem::remove(late);
}

void clockPropagation(Database& db)
{
  const auto library = db.liberty();
  STADC.clear();
  db = Database{};
  db.liberty() = library;
  design(db);
  for (const auto* command : {"create_clock -name clk -period 10 [get_ports A]", "set_propagated_clock [all_clocks]"})
    require(SdcCommand::getInst().evalString(command) == TCL_OK, command);
  GraphBuilder(db).build();
  STADC.initialize(db.graph());
  ClockPropagator(db, STADC).propagate();
  const auto* clock = db.graph().driverPoint("u:Y").find_clock_state("clk");
  require(clock != nullptr, "paired macro lost propagated clock");
  for (auto mode : {AnalysisType::kMax, AnalysisType::kMin}) {
    const auto arrival = clock->arrival(mode, TransType::kRise);
    require(arrival && std::abs(*arrival - (mode == AnalysisType::kMax ? .2 : .9)) < 1e-9, "clock propagation selected the wrong early/late model");
  }
}

void scalarSdf(Database& db)
{
  TimingCellArc arc;
  arc.setAnalysisType(AnalysisType::kMin);
  arc.set_delay_min(.9);
  arc.set_delay_max(.2);
  for (bool has_variant : {false, true}) {
    if (has_variant)
      arc.get_timing_arc_list().emplace_back();
    auto values = SdfValueExtractor(db).cellArcDelays(db.network().instances().at("u"), arc);
    auto& delay = values.at({});
    require(delay.get_rise_min_delay() == .9 && delay.get_fall_min_delay() == .9 && !delay.get_rise_max_delay() && !delay.get_fall_max_delay(),
            "scalar SDF fallback invented an inactive analysis lane");
  }
}
}  // namespace

int main()
{
  Logger::initInst();
  SdcCommand::initInst();
  sdc::registerSdcCommands(SdcCommand::getInst());
  DataManager::initInst();
  DelayCalculator::initInst();
  STADM.getConfig().thread_number = 1;
  const auto late = fixture("max"), early = fixture("min"), wrong = fixture("wrong", 125.);
  auto& db = STADM.getDatabase();
  design(db);
  require(dmInst->readLib({early.string(), late.string()}), "fixture parse failed");
  ReadLiberty(db.liberty(), db.network()).read({early.string()});
  checkModel(db);
  propagation(db);
  clockPropagation(db);
  scalarSdf(db);
  for (const auto& paths : std::vector<std::vector<std::string>>{{"not-loaded.lib"}, {early.string(), early.string()}, {late.string(), early.string()}}) {
    bool rejected = false;
    try {
      ReadLiberty(db.liberty(), db.network()).read(paths);
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    require(rejected, "invalid min-library selection was silently accepted");
  }
  require(dmInst->readLib({late.string(), wrong.string()}), "PVT fixture parse failed");
  bool rejected = false;
  try {
    ReadLiberty(db.liberty(), db.network()).read({wrong.string()});
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  require(rejected, "mismatched PVT was silently paired");
  checkMetadata(db);
  checkPartialDelayCoverage(db, false);
  checkPartialDelayCoverage(db, true);
  checkClockRoleChanges(db);
  checkFallbackModels(db);
  checkTransitionCoverage(db);
  checkConditionalCoverage(db);
  require(dmInst->readLib({late.string()}), "reload failed");
  ReadLiberty(db.liberty(), db.network()).read();
  const auto& arcs = db.liberty().get_cell_map().at("macro").get_cell_arc_list();
  require(arcs.size() == 1 && arcs.front().supportsAnalysis(AnalysisType::kMin) && arcs.front().supportsAnalysis(AnalysisType::kMax),
          "reload retained stale paired models or changed ordinary-library semantics");
  for (const auto& file : {late, early, wrong})
    std::filesystem::remove(file);
  DelayCalculator::destroyInst();
  DataManager::destroyInst();
  SdcCommand::destroyInst();
  Logger::destroyInst();
}
