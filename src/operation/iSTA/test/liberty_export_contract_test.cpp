// SPDX-License-Identifier: MulanPSL-2.0
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "Config.hpp"
#include "Database.hpp"
#include "LibertyDataExporter.hpp"
#include "STAInterface.hpp"
#include "TimingData.hpp"
#include "TimingDataExporter.hpp"
#include "liberty/LibertyLibrary.hpp"

namespace {
using namespace ista;

void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}

void checkUnreadyExport()
{
  bool rejected = false;
  try {
    static_cast<void>(STAInterface::getInst().exportTimingData());
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  STAInterface::destroyInst();
  require(rejected, "timing export accepted an uninitialized session");
}

void checkRectangularTableExport()
{
  LibertyLibrary library;
  auto& cell = library.get_cell_map()["sample"];
  cell.set_cell_name("sample");

  TimingTable table;
  table.set_variable_type1(TimingTableVariableType::kOutputCapacitance);
  table.set_variable_type2(TimingTableVariableType::kInputTransition);
  table.set_axis_list({{2.0, 4.0}, {10.0, 20.0, 30.0}});
  table.set_value_list({1.0, 2.0, 3.0, 4.0, 5.0, 6.0});

  TimingArc arc;
  arc.set_time_unit_scale(100.0);
  arc.set_cap_unit_scale(2.0);
  arc.set_sense(TimingArcSense::kPositive);
  arc.get_delay_table_map()[TransType::kRise] = table;
  // Scalar tables have no axes and must still receive the time scale.
  TimingTable scalar;
  scalar.set_value_list({7.0});
  arc.get_slew_table_map()[TransType::kFall] = scalar;
  TimingCellArc cell_arc;
  cell_arc.set_source_port("A");
  cell_arc.set_sink_port("Y");
  cell_arc.get_timing_arc_list().push_back(arc);
  cell.get_cell_arc_list().push_back(cell_arc);

  TimingCheckArc check;
  check.set_clock_port("CK");
  check.set_data_port("D");
  check.set_clock_trans_type(TransType::kFall);
  check.set_check_type(TimingCheckType::kSetup);
  table.set_variable_type1(TimingTableVariableType::kConstrainedTransition);
  table.set_variable_type2(TimingTableVariableType::kInputTransition);
  arc.get_delay_table_map().clear();
  arc.get_slew_table_map().clear();
  arc.get_check_table_map()[TransType::kFall] = table;
  check.get_timing_arc_list().push_back(arc);
  cell.get_check_arc_list().push_back(check);

  const auto cells = LibertyDataExporter::exportCells(library, TimingTimeUnit::kNS, TimingCapacitiveUnit::kPF);
  require(cells.size() == 1 && cells.front().arcs.size() == 2, "export lost delay/check arcs");
  const auto& delay = cells.front().arcs[0];
  require(delay.source_port == "A" && delay.sink_port == "Y" && delay.sense == 1, "delay arc identity changed");
  require(delay.rise_delay.axes == std::vector<std::vector<double>>{{100.0, 200.0, 300.0}, {1.0, 2.0}},
          "capacitance-first rectangular LUT axes were not scaled and swapped");
  require(delay.rise_delay.values == std::vector<double>{10.0, 40.0, 20.0, 50.0, 30.0, 60.0}, "rectangular LUT values were not transposed and scaled");
  require(delay.fall_delay.values.empty(), "missing transition table was synthesized");
  require(delay.fall_slew.axes.empty() && delay.fall_slew.values == std::vector<double>{70.0}, "scalar slew export changed");
  const auto& exported_check = cells.front().arcs[1];
  require(exported_check.source_port == "CK" && exported_check.sink_port == "D" && exported_check.trigger == -1, "check arc identity changed");
  require(exported_check.check_type == static_cast<int32_t>(TimingCheckType::kSetup), "check type changed");
  require(exported_check.fall_check.axes == std::vector<std::vector<double>>{{100.0, 200.0, 300.0}, {20.0, 40.0}},
          "constrained-transition LUT axes were not scaled and swapped");
  require(exported_check.fall_check.values == std::vector<double>{10.0, 40.0, 20.0, 50.0, 30.0, 60.0}, "check LUT values changed");
  require(exported_check.fall_delay.axes == exported_check.fall_check.axes && exported_check.fall_delay.values == exported_check.fall_check.values,
          "legacy check-as-delay export changed");
  auto& source_table = cell.get_cell_arc_list().front().get_timing_arc_list().front().get_delay_table_map().at(TransType::kRise);
  require(source_table.get_axis_list() == std::vector<std::vector<double>>{{2.0, 4.0}, {10.0, 20.0, 30.0}}, "export mutated source LUT axes");
  require(source_table.get_value_list() == std::vector<double>{1.0, 2.0, 3.0, 4.0, 5.0, 6.0}, "export mutated source LUT values");
}
void checkTransitionCapacitanceExport()
{
  LibertyLibrary library;
  auto& cell = library.get_cell_map()["sample"];
  cell.set_cell_name("sample");
  auto& pin = cell.get_port_map()["A"];
  pin.set_capacitance(0.002);
  pin.get_trans_capacitance_map()[AnalysisType::kMax] = {{TransType::kRise, 0.006}, {TransType::kFall, 0.007}};
  pin.get_trans_capacitance_map()[AnalysisType::kMin] = {{TransType::kRise, 0.0018}, {TransType::kFall, 0.0017}};
  const auto cells = LibertyDataExporter::exportCells(library, TimingTimeUnit::kNS, TimingCapacitiveUnit::kPF);
  const auto& port = cells.at(0).ports.at(0);
  require(
      std::vector<double>{port.capacitance_pf, port.rise_capacitance_pf, port.fall_capacitance_pf, port.min_rise_capacitance_pf, port.min_fall_capacitance_pf}
          == std::vector<double>{0.002, 0.006, 0.007, 0.0018, 0.0017},
      "min pin capacitance was substituted with the max transition range");
}

void checkScopedModelExport()
{
  LibertyLibrary library;
  auto& cell = library.get_cell_map()["macro"];
  cell.set_cell_name("macro");
  TimingCellArc arc;
  arc.setAnalysisType(AnalysisType::kMin);
  cell.get_cell_arc_list().push_back(arc);
  bool rejected = false;
  try {
    static_cast<void>(LibertyDataExporter::exportCells(library, TimingTimeUnit::kNS, TimingCapacitiveUnit::kPF));
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  require(rejected, "optimization snapshot silently discarded the paired model's analysis identity");
}

void addCell(LibertyLibrary& library, const std::string& name, const std::string& library_name, double area, double leakage, double resistance, bool inverting)
{
  auto& cell = library.get_cell_map()[name];
  cell.set_cell_name(name);
  cell.set_library_name(library_name);
  cell.set_area(area);
  cell.set_leakage_power(leakage);
  auto& input = cell.get_port_map()["A"];
  input.set_port_name("A");
  input.set_is_input(true);
  auto& output = cell.get_port_map()["Y"];
  output.set_port_name("Y");
  output.set_is_output(true);
  LogicExpressionTerm term;
  term.set_operation_type(LogicOperationType::kPort);
  term.set_port_name("A");
  output.get_function_expression().get_term_list().push_back(term);
  if (inverting) {
    term.set_operation_type(LogicOperationType::kNot);
    output.get_function_expression().get_term_list().push_back(term);
  }
  TimingTable table;
  table.set_variable_type1(TimingTableVariableType::kInputTransition);
  table.set_variable_type2(TimingTableVariableType::kOutputCapacitance);
  table.set_axis_list({{0.1}, {0.0, 1.0}});
  table.set_value_list({0.0, resistance});
  TimingArc arc;
  arc.set_time_unit_scale(1.0);
  arc.set_cap_unit_scale(1.0);
  arc.set_sense(inverting ? TimingArcSense::kNegative : TimingArcSense::kPositive);
  arc.get_delay_table_map()[TransType::kRise] = table;
  TimingCellArc cell_arc;
  cell_arc.set_source_port("A");
  cell_arc.set_sink_port("Y");
  cell_arc.get_timing_arc_list().push_back(arc);
  cell.get_cell_arc_list().push_back(cell_arc);
}

// Give a cell's output an enable condition, optionally inverted, so two
// otherwise identical masters can differ only in enable polarity.
void setOutputEnable(LibertyLibrary& library, const std::string& name, const std::string& enable_port, bool active_low)
{
  auto& port = library.get_cell_map().at(name).get_port_map().at("Y");
  LogicExpressionTerm term;
  term.set_operation_type(LogicOperationType::kPort);
  term.set_port_name(enable_port);
  port.get_three_state_expression().get_term_list().push_back(term);
  if (active_low) {
    term.set_operation_type(LogicOperationType::kNot);
    port.get_three_state_expression().get_term_list().push_back(term);
  }
  auto& enable = library.get_cell_map().at(name).get_port_map()[enable_port];
  enable.set_port_name(enable_port);
  enable.set_is_input(true);
}

void checkTriStateEnableSplitsFamilies()
{
  // Equal data functions are not equivalence: a master that disables on the
  // opposite condition, or does not tri-state at all, is not a substitute.
  LibertyLibrary library;
  addCell(library, "plain_driver", "lib", 1.0, 1.0, 4.0, false);
  addCell(library, "enable_high", "lib", 1.0, 1.0, 4.0, false);
  addCell(library, "enable_low", "lib", 1.0, 1.0, 4.0, false);
  setOutputEnable(library, "enable_high", "OE", false);
  setOutputEnable(library, "enable_low", "OE", true);
  std::map<std::string, int32_t> family;
  for (const auto& cell : LibertyDataExporter::exportCells(library, TimingTimeUnit::kNS, TimingCapacitiveUnit::kPF))
    family.emplace(cell.name, cell.main_id);
  require(family.at("enable_high") != family.at("enable_low"), "opposite tri-state enables shared a family");
  require(family.at("plain_driver") != family.at("enable_high"), "a plain driver shared a family with a tri-state master");
  require(family.at("plain_driver") != family.at("enable_low"), "a plain driver shared a family with a tri-state master");
}

void checkLibertyCellFamilies()
{
  // Names carry no process convention: families, drives and VTs come from
  // functions, footprints, delay slopes, source libraries and leakage only.
  LibertyLibrary library;
  addCell(library, "slow_weak", "slow_lib", 1.0, 1.0, 8.0, false);
  addCell(library, "slow_mid", "slow_lib", 1.0, 1.0, 4.0, false);
  addCell(library, "slow_strong", "slow_lib", 2.0, 2.0, 2.0, false);
  addCell(library, "fast_weak", "fast_lib", 1.0, 3.0, 6.0, false);
  addCell(library, "fast_mid", "fast_lib", 1.0, 3.0, 3.0, false);
  addCell(library, "fast_strong", "fast_lib", 2.0, 6.0, 1.5, false);
  addCell(library, "inverter", "slow_lib", 1.0, 1.0, 4.0, true);
  std::map<std::string, std::tuple<int32_t, int32_t, int32_t>> coordinates;
  for (const auto& cell : LibertyDataExporter::exportCells(library, TimingTimeUnit::kNS, TimingCapacitiveUnit::kPF))
    coordinates.emplace(cell.name, std::make_tuple(cell.main_id, cell.size_index, cell.vt_index));
  const int32_t buffer = std::get<0>(coordinates.at("slow_weak"));
  const int32_t inverter = std::get<0>(coordinates.at("inverter"));
  require(buffer != inverter, "cells with different logic shared a family");
  const std::map<std::string, std::tuple<int32_t, int32_t, int32_t>> expected{
      {"slow_weak", {buffer, 1, 0}}, {"slow_mid", {buffer, 2, 0}},    {"slow_strong", {buffer, 3, 0}}, {"fast_weak", {buffer, 1, 1}},
      {"fast_mid", {buffer, 2, 1}},  {"fast_strong", {buffer, 3, 1}}, {"inverter", {inverter, 1, 0}}};
  require(coordinates == expected, "Liberty-derived family coordinates changed");
}

LogicExpression portExpr(const std::string& port_name, bool inverted = false)
{
  LogicExpression expr;
  LogicExpressionTerm term;
  term.set_operation_type(LogicOperationType::kPort);
  term.set_port_name(port_name);
  expr.get_term_list().push_back(term);
  if (inverted) {
    term.set_operation_type(LogicOperationType::kNot);
    term.set_port_name("");
    expr.get_term_list().push_back(term);
  }
  return expr;
}

void addSequentialCell(
    LibertyLibrary& library,
    const std::string& name,
    const std::string& library_name,
    double area,
    double leakage,
    double resistance,
    const std::string& state_q,
    const std::string& state_qn,
    bool output_uses_qn = false,
    bool negedge_clk = false,
    const std::string& clear_port = "",
    const std::string& preset_port = "",
    const std::string& clear_preset_var1 = "")
{
  auto& cell = library.get_cell_map()[name];
  cell.set_cell_name(name);
  cell.set_library_name(library_name);
  cell.set_area(area);
  cell.set_leakage_power(leakage);
  cell.set_is_sequential(true);

  auto& ck = cell.get_port_map()["CK"];
  ck.set_port_name("CK");
  ck.set_is_input(true);
  ck.set_is_clock(true);
  auto& d = cell.get_port_map()["D"];
  d.set_port_name("D");
  d.set_is_input(true);
  auto& q = cell.get_port_map()["Q"];
  q.set_port_name("Q");
  q.set_is_output(true);
  q.set_function_expression(portExpr(output_uses_qn ? state_qn : state_q));

  LibertySequentialGroup group;
  group.is_latch = false;
  group.state_variables = {state_q, state_qn};
  group.expressions.emplace("clocked_on", portExpr("CK", negedge_clk));
  group.expressions.emplace("next_state", portExpr("D"));
  if (!clear_port.empty()) {
    auto& rn = cell.get_port_map()[clear_port];
    rn.set_port_name(clear_port);
    rn.set_is_input(true);
    group.expressions.emplace("clear", portExpr(clear_port, true));
  }
  if (!preset_port.empty()) {
    auto& sn = cell.get_port_map()[preset_port];
    sn.set_port_name(preset_port);
    sn.set_is_input(true);
    group.expressions.emplace("preset", portExpr(preset_port, true));
  }
  if (!clear_preset_var1.empty())
    group.raw_attributes.emplace("clear_preset_var1", clear_preset_var1);
  cell.get_sequential_groups().push_back(std::move(group));

  TimingTable table;
  table.set_variable_type1(TimingTableVariableType::kInputTransition);
  table.set_variable_type2(TimingTableVariableType::kOutputCapacitance);
  table.set_axis_list({{0.1}, {0.0, 1.0}});
  table.set_value_list({0.0, resistance});
  TimingArc arc;
  arc.set_time_unit_scale(1.0);
  arc.set_cap_unit_scale(1.0);
  arc.set_sense(TimingArcSense::kNonUnate);
  arc.set_trigger_trans_type(negedge_clk ? TransType::kFall : TransType::kRise);
  arc.get_delay_table_map()[TransType::kRise] = table;
  TimingCellArc cell_arc;
  cell_arc.set_source_port("CK");
  cell_arc.set_sink_port("Q");
  cell_arc.get_timing_arc_list().push_back(arc);
  cell.get_cell_arc_list().push_back(cell_arc);
}

void checkSequentialCellFamilies()
{
  LibertyLibrary library;
  // Equivalent DFFQ drives and VTs, even when internal state names differ across libraries.
  addSequentialCell(library, "dffq_x1_hvt", "hvt_lib", 4.0, 1.0, 8.0, "IQ", "IQN");
  addSequentialCell(library, "dffq_x2_hvt", "hvt_lib", 6.0, 1.5, 4.0, "IQ", "IQN");
  addSequentialCell(library, "dffq_x1_lvt", "lvt_lib", 4.0, 3.0, 6.0, "S0", "S1");
  addSequentialCell(library, "dffq_x2_lvt", "lvt_lib", 6.0, 4.5, 3.0, "S0", "S1");
  // Distinct sequential semantics must stay in separate families.
  addSequentialCell(library, "dffq_inv_out", "hvt_lib", 4.0, 1.0, 8.0, "IQ", "IQN", true);
  addSequentialCell(library, "dffnq_x1", "hvt_lib", 4.0, 1.0, 8.0, "IQ", "IQN", false, true);
  addSequentialCell(library, "dffrq_x1", "hvt_lib", 5.0, 1.0, 8.0, "IQ", "IQN", false, false, "RN");
  addSequentialCell(library, "dffsr_h", "hvt_lib", 6.0, 1.0, 8.0, "IQ", "IQN", false, false, "RN", "SN", "H");
  addSequentialCell(library, "dffsr_l", "hvt_lib", 6.0, 1.0, 8.0, "IQ", "IQN", false, false, "RN", "SN", "L");
  // Unannotated sequential blackbox (no ff/latch group) and clock gate stay singletons.
  addSequentialCell(library, "dffq_unannotated_a", "hvt_lib", 4.0, 1.0, 8.0, "IQ", "IQN");
  addSequentialCell(library, "dffq_unannotated_b", "hvt_lib", 6.0, 1.5, 4.0, "IQ", "IQN");
  library.get_cell_map().at("dffq_unannotated_a").get_sequential_groups().clear();
  library.get_cell_map().at("dffq_unannotated_b").get_sequential_groups().clear();
  addSequentialCell(library, "icg_a", "hvt_lib", 4.0, 1.0, 8.0, "IQ", "IQN");
  addSequentialCell(library, "icg_b", "hvt_lib", 6.0, 1.5, 4.0, "IQ", "IQN");
  library.get_cell_map().at("icg_a").set_is_clock_gating(true);
  library.get_cell_map().at("icg_b").set_is_clock_gating(true);

  std::map<std::string, std::tuple<int32_t, int32_t, int32_t>> coordinates;
  for (const auto& cell : LibertyDataExporter::exportCells(library, TimingTimeUnit::kNS, TimingCapacitiveUnit::kPF))
    coordinates.emplace(cell.name, std::make_tuple(cell.main_id, cell.size_index, cell.vt_index));

  const int32_t dffq = std::get<0>(coordinates.at("dffq_x1_hvt"));
  require(coordinates.at("dffq_x1_hvt") == std::make_tuple(dffq, 1, 0), "dffq_x1_hvt coordinates wrong");
  require(coordinates.at("dffq_x2_hvt") == std::make_tuple(dffq, 2, 0), "dffq_x2_hvt coordinates wrong");
  require(coordinates.at("dffq_x1_lvt") == std::make_tuple(dffq, 1, 1), "dffq_x1_lvt coordinates wrong");
  require(coordinates.at("dffq_x2_lvt") == std::make_tuple(dffq, 2, 1), "dffq_x2_lvt coordinates wrong");
  require(std::get<0>(coordinates.at("dffq_inv_out")) != dffq, "inverted Q output shared a sequential family");
  require(std::get<0>(coordinates.at("dffnq_x1")) != dffq, "falling-edge FF shared a rising-edge family");
  require(std::get<0>(coordinates.at("dffrq_x1")) != dffq, "async-clear FF shared a plain FF family");
  require(std::get<0>(coordinates.at("dffsr_h")) != std::get<0>(coordinates.at("dffsr_l")),
          "clear/preset priority conflict shared a sequential family");
  require(std::get<0>(coordinates.at("dffq_unannotated_a")) != std::get<0>(coordinates.at("dffq_unannotated_b")),
          "sequential cells without ff/latch state equations shared a family");
  require(std::get<0>(coordinates.at("icg_a")) != std::get<0>(coordinates.at("icg_b")),
          "clock-gating cells shared a sizing family");
}

void checkEndpointIdentity()
{
  for (bool reverse : {false, true}) {
    Database db;
    Config config;
    auto& instance = db.network().instances()["ff"];
    instance.set_cell_name("FF");
    auto& cell = db.liberty().get_cell_map()["FF"];
    cell.set_cell_name("FF");
    for (const auto* name : {"CK", "D"}) {
      auto& pin = db.network().pins()[std::string("ff:") + name];
      pin.set_instance_name(db.strings(), "ff");
      pin.set_pin_name(db.strings(), name);
    }
    for (auto edge : {TransType::kRise, TransType::kFall}) {
      TimingCheckArc check;
      check.set_clock_port("CK");
      check.set_data_port("D");
      check.set_clock_trans_type(edge);
      check.set_check_type(TimingCheckType::kSetup);
      for (int condition : {0, 1}) {
        TimingArc arc;
        arc.set_arc_idx(condition);
        arc.set_trigger_trans_type(edge);
        LogicExpression expression;
        LogicExpressionTerm term;
        term.set_operation_type(LogicOperationType::kPort);
        term.set_port_name(condition == 0 ? "EN" : "MODE");
        expression.get_term_list().push_back(term);
        arc.set_when_expression(expression);
        arc.get_check_table_map()[TransType::kRise].set_value_list({(edge == TransType::kRise ? 1.0 : 3.0) + condition});
        check.get_timing_arc_list().push_back(arc);
      }
      cell.get_check_arc_list().push_back(check);
      check.set_clock_port("ff:CK");
      check.set_data_port("ff:D");
      instance.get_check_arc_list().push_back(check);
    }
    if (reverse)
      std::reverse(cell.get_check_arc_list().begin(), cell.get_check_arc_list().end());
    const auto result = TimingDataExporter::exportData(db, config);
    require(result.timing_check_arcs.size() == 4, "endpoint checks lost");
    std::set<double> values;
    for (std::size_t i = 0; i < 4; ++i) {
      const auto& endpoint = result.timing_check_arcs[i];
      require(endpoint.library_arc_id >= 0, "check identity not mapped");
      const auto& arc = result.lib_cells.front().arcs.at(endpoint.library_arc_id);
      require(arc.trigger == endpoint.timing_type, "capture edge mapped to another LUT");
      const double value = arc.rise_check.values.at(0);
      require(endpoint.timing_type == 1 ? (value == 1000.0 || value == 2000.0) : (value == 3000.0 || value == 4000.0),
              "capture edge selected another edge's table");
      values.insert(value);
    }
    require(values == std::set<double>{1000, 2000, 3000, 4000}, "conditional check mapped to another LUT");
  }
}

void checkDiagnosticOrder()
{
  Database database;
  Config config;
  // Repeated malformed graph arcs share one message; undriven nets produce
  // distinct messages that must retain network traversal order.
  database.graph().arcs().resize(3);
  for (const auto* name : {"z", "a", "m"})
    database.network().nets()[name].set_net_name(name);
  const auto result = TimingDataExporter::exportData(database, config);
  require(result.diagnostics
              == std::vector<std::string>{"unsupported arc with missing pin identity", "net without a resolved driver: a", "net without a resolved driver: m",
                                          "net without a resolved driver: z", "no constrained start points exported", "no constrained end points exported",
                                          "no sequential clock pins exported"},
          "diagnostic deduplication lost first-occurrence order or distinct messages");
}
void checkSdcElectricalLimitExport()
{
  Database database;
  Config config;
  auto& cell = database.liberty().get_cell_map()["BUF"];
  cell.set_cell_name("BUF");
  auto& port = cell.get_port_map()["Y"];
  port.set_max_transition(0.8);
  port.set_max_capacitance(0.5);
  database.sdc().electricalLimits().set({ElectricalRule::kTransition, LimitObject::kDesign, "top", false, TransType::kNone, 0.4});
  database.sdc().electricalLimits().set({ElectricalRule::kCapacitance, LimitObject::kDesign, "top", false, TransType::kNone, 0.2});
  const auto result = TimingDataExporter::exportData(database, config);
  const auto& exported_port = result.lib_cells.at(0).ports.at(0);
  require(exported_port.max_slew_ps == 400.0, "design max_transition did not restrict exported max_slew_ps");
  require(exported_port.max_capacitance_pf == 0.2, "design max_capacitance did not restrict exported max_capacitance_pf");
}
}  // namespace

int main()
{
  checkEndpointIdentity();
  checkUnreadyExport();
  checkRectangularTableExport();
  checkTransitionCapacitanceExport();
  checkScopedModelExport();
  checkLibertyCellFamilies();
  checkSequentialCellFamilies();
  checkTriStateEnableSplitsFamilies();
  checkDiagnosticOrder();
  checkSdcElectricalLimitExport();
}
