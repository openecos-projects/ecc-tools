// SPDX-License-Identifier: MulanPSL-2.0
//
// The gate enable depends on a flop that the gate clocks:
//
//   clk ----+--------------> gate:C
//           +--> latch:GN    gate:Y --> ff:CK, ff_next:CK
//   ff:Q --> latch:D, latch:Q --> gate:E      ff:Q --> ff_next:D
//
// Whichever pin the graph walk meets first, the flops must stay clocked and the
// enable must stay checked.
#include <algorithm>
#include <cmath>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "DelayCalculator.hpp"
#include "TimingAnalyzer.hpp"
using namespace ista;
namespace {
constexpr double kPeriod = 10.0;
constexpr double kGateDelay = 0.1;
constexpr double kClockToQ = 0.2;

enum class Design
{
  kNoFeedback,
  kLatchGate,
  kFlopGate,
  kGateChain
};

struct Names
{
  std::string gate;
  std::string latch;
  std::string ff;
  std::string next;
};

TimingCellArc makeArc(const std::string& source, const std::string& sink, double delay, TransType trigger, bool is_latch_data)
{
  TimingCellArc arc;
  arc.set_source_port(source);
  arc.set_sink_port(sink);
  arc.set_delay(delay);
  arc.set_delay_min(delay);
  arc.set_delay_max(delay);
  arc.set_is_clock_arc(trigger != TransType::kNone);
  arc.set_is_latch_data_arc(is_latch_data);
  TimingArc variant;
  variant.set_arc_idx(0);
  variant.set_sense(trigger != TransType::kNone ? TimingArcSense::kNonUnate : TimingArcSense::kPositive);
  if (trigger != TransType::kNone)
    variant.set_trigger_trans_type(trigger);
  for (auto edge : {TransType::kRise, TransType::kFall}) {
    variant.get_delay_table_map()[edge].set_value_list({delay});
    variant.get_slew_table_map()[edge].set_value_list({0.05});
  }
  arc.get_timing_arc_list().push_back(variant);
  return arc;
}

LibertyCell& addCell(Database& db, const std::string& name, const std::vector<std::string>& inputs, const std::string& output, const std::string& clock)
{
  auto& cell = db.liberty().get_cell_map()[name];
  cell.set_cell_name(name);
  cell.set_is_sequential(!clock.empty());
  for (const auto& port : inputs) {
    cell.get_port_map()[port].set_port_name(port);
    cell.get_port_map()[port].set_is_input(true);
    cell.get_port_map()[port].set_is_clock(port == clock);
  }
  cell.get_port_map()[output].set_port_name(output);
  cell.get_port_map()[output].set_is_output(true);
  return cell;
}

void addPin(Database& db, const std::string& instance, const std::string& port, PinDirection direction)
{
  const std::string name = instance.empty() ? port : instance + ":" + port;
  auto& pin = db.network().pins()[name];
  pin.set_full_name(db.strings(), name);
  pin.set_pin_name(db.strings(), port);
  pin.set_instance_name(db.strings(), instance);
  pin.set_is_port(instance.empty());
  pin.set_direction(direction);
  if (!instance.empty())
    db.network().instances()[instance].get_pin_name_list().push_back(name);
}

void addInstance(Database& db, const std::string& name, LibertyCell& cell, const std::string& clock)
{
  auto& instance = db.network().instances()[name];
  instance.set_instance_name(name);
  instance.set_cell_name(cell.get_cell_name());
  for (auto& [port, liberty_port] : cell.get_port_map())
    addPin(db, name, port, liberty_port.get_is_output() ? PinDirection::kOutput : PinDirection::kInput);
  if (!clock.empty()) {
    instance.set_is_sequential(true);
    instance.set_clock_pin_name(name + ":" + clock);
    instance.set_data_pin_name(name + ":D");
    instance.set_output_pin_name(name + ":Q");
    instance.set_clock_to_q_arc(cell.get_cell_arc_list().front());
  }
}

void addNet(Database& db, const std::string& name, const std::vector<std::string>& pins)
{
  auto& net = db.network().nets()[name];
  net.set_net_name(name);
  net.set_pin_name_list(pins);
  for (const auto& pin : pins)
    db.network().pins().at(pin).set_net_name(db.strings(), name);
}

void addCells(Database& db)
{
  auto& clock = db.sdc().get_clock_map()["clk"];
  clock.set_clock_name("clk");
  clock.set_period(kPeriod);
  clock.set_rise_edge(0.0);
  clock.set_fall_edge(kPeriod / 2);
  clock.set_source_list({"clk"});
  clock.set_is_propagated(true);

  auto& ff = addCell(db, "DFF", {"CK", "D"}, "Q", "CK");
  ff.get_cell_arc_list().push_back(makeArc("CK", "Q", kClockToQ, TransType::kRise, false));
  for (const auto& [name, open] : {std::pair{"LATN", TransType::kFall}, std::pair{"LATP", TransType::kRise}}) {
    auto& latch = addCell(db, name, {"GN", "D"}, "Q", "GN");
    latch.get_cell_arc_list().push_back(makeArc("GN", "Q", kClockToQ, open, false));
    latch.get_cell_arc_list().push_back(makeArc("D", "Q", kClockToQ, TransType::kNone, true));
  }
  auto& gate = addCell(db, "AND2", {"C", "E"}, "Y", "");
  gate.get_cell_arc_list().push_back(makeArc("C", "Y", kGateDelay, TransType::kNone, false));
  gate.get_cell_arc_list().push_back(makeArc("E", "Y", kGateDelay, TransType::kNone, false));
  LogicExpressionTerm c, e, op;
  c.set_operation_type(LogicOperationType::kPort);
  c.set_port_name("C");
  e.set_operation_type(LogicOperationType::kPort);
  e.set_port_name("E");
  op.set_operation_type(LogicOperationType::kAnd);
  LogicExpression function;
  function.set_term_list({c, e, op});
  gate.get_port_map()["Y"].set_function_expression(function);

  addPin(db, "", "clk", PinDirection::kInput);
  addPin(db, "", "data", PinDirection::kInput);
}

void addInstance(Database& db, const std::string& name, const std::string& cell)
{
  auto& liberty_cell = db.liberty().get_cell_map().at(cell);
  addInstance(db, name, liberty_cell, cell == "DFF" ? "CK" : cell == "AND2" ? "" : "GN");
}

void run(Database& db)
{
  Config config;
  DelayCalculator delay(db, config);
  TimingAnalyzer(db, delay).analyze();
}

std::vector<std::string> cuts(Database& db)
{
  std::vector<std::string> result;
  for (auto& arc : db.graph().arcs())
    if (arc.get_is_loop_disable())
      result.push_back(arc.get_source_pin(db.strings()) + " -> " + arc.get_sink_pin(db.strings()));
  return result;
}

std::optional<double> registerArrival(Database& db, const std::string& pin)
{
  std::optional<double> latest;
  auto& modes = db.graph().points().at(pin).get_path_state_map();
  const auto mode = modes.find(AnalysisType::kMax);
  if (mode == modes.end())
    return latest;
  const auto source = mode->second.find(PathSourceType::kRegister);
  if (source == mode->second.end())
    return latest;
  for (const auto& [edge, states] : source->second)
    for (const auto& [tag, state] : states)
      if (!latest || state.get_arrival() > *latest)
        latest = state.get_arrival();
  return latest;
}

std::optional<double> gatingSlack(Database& db, const std::string& pin, TimingCheckType type)
{
  std::optional<double> worst;
  for (const auto& group : db.pathGroups())
    if (const auto endpoint = group.endpointPaths().find(pin); endpoint != group.endpointPaths().end())
      for (const auto& path : endpoint->second)
        if (path.get_check_type() == type && (!worst || path.get_slack() < *worst))
          worst = path.get_slack();
  return worst;
}

class Report
{
 public:
  explicit Report(std::string label) : _label(std::move(label)) {}
  void require(bool condition, const std::string& message)
  {
    if (!condition)
      _failures.push_back(message);
  }
  void near(std::optional<double> actual, double expected, const std::string& what)
  {
    require(actual && std::abs(*actual - expected) < 1e-9, what + " is " + (actual ? std::to_string(*actual) : "missing") + ", expected " + std::to_string(expected));
  }
  bool finish(Database& db)
  {
    std::cout << "case " << _label << (_failures.empty() ? ": ok" : ": FAIL") << "\n";
    for (const auto& cut : cuts(db))
      std::cout << "  cut: " << cut << "\n";
    for (const auto& failure : _failures)
      std::cout << "  " << failure << "\n";
    return _failures.empty();
  }

 private:
  std::string _label;
  std::vector<std::string> _failures;
};

bool checkGate(const std::string& label, const Names& names, Design design)
{
  Database db;
  db.network().setName("clock_loop");
  addCells(db);
  addInstance(db, names.gate, "AND2");
  addInstance(db, names.latch, "LATN");
  addInstance(db, names.ff, "DFF");
  addInstance(db, names.next, "DFF");
  const bool chain = design == Design::kGateChain;
  const bool flop_enable = design == Design::kFlopGate;
  std::vector<std::string> clk{"clk", names.latch + ":GN", names.gate + ":C"};
  std::vector<std::string> enable{(flop_enable ? names.ff : names.latch) + ":Q", names.gate + ":E"};
  std::vector<std::string> ff_q;
  if (!flop_enable)
    ff_q.push_back(names.ff + ":Q");
  std::vector<std::string>& ff_loads = flop_enable ? enable : ff_q;
  ff_loads.push_back(names.next + ":D");
  std::vector<std::string> data{"data", names.ff + ":D"};
  (design == Design::kNoFeedback ? data : ff_loads).push_back(names.latch + ":D");
  if (chain) {
    addInstance(db, "root_gate", "AND2");
    clk = {"clk", names.latch + ":GN", "root_gate:C"};
    enable.push_back("root_gate:E");
    addNet(db, "root_clk", {"root_gate:Y", names.gate + ":C"});
  }
  addNet(db, "clk", clk);
  addNet(db, "gated_clk", {names.gate + ":Y", names.ff + ":CK", names.next + ":CK"});
  addNet(db, "enable", enable);
  addNet(db, "data", data);
  if (!ff_q.empty())
    addNet(db, "ff_q", ff_q);
  run(db);

  Report report(label);
  const double clock_arrival = kGateDelay * (chain ? 2 : 1);
  const double launch = clock_arrival + kClockToQ;
  for (const auto& pin : {names.ff + ":CK", names.next + ":CK"})
    report.require(db.graph().points().at(pin).get_clock_state_map().contains("clk"), pin + " has no clock");
  report.near(registerArrival(db, names.ff + ":Q"), launch, names.ff + ":Q arrival");
  report.near(registerArrival(db, names.next + ":D"), launch, names.next + ":D arrival");
  if (design != Design::kNoFeedback)
    report.near(registerArrival(db, names.latch + ":D"), launch, names.latch + ":D arrival");
  // The latch opens on the falling edge. A flop drives the enable directly.
  const double enable_arrival = flop_enable ? launch : kPeriod / 2 + kClockToQ;
  std::vector<std::string> gates{names.gate};
  if (chain)
    gates.push_back("root_gate");
  for (const auto& gate : gates) {
    const double gate_clock = chain && gate == names.gate ? kGateDelay : 0.0;
    report.require(db.graph().clockGatingChecks().contains(gate + ":E"), gate + ":E has no clock-gating check");
    report.near(registerArrival(db, gate + ":E"), enable_arrival, gate + ":E arrival");
    report.near(gatingSlack(db, gate + ":E", TimingCheckType::kClockGatingSetup), kPeriod + gate_clock - enable_arrival, gate + ":E gating setup slack");
  }
  for (auto& arc : db.graph().arcs())
    if (arc.get_is_loop_disable())
      report.require(arc.get_source_pin(db.strings()).ends_with(":E"), "the loop was not cut at a gate enable");
  if (design == Design::kNoFeedback)
    report.require(cuts(db).empty(), "an acyclic design was cut");
  return report.finish(db);
}

// Two latches of opposite phase feeding each other: no clock arc in the loop.
bool checkLatchLoop(const std::string& low, const std::string& high)
{
  Database db;
  db.network().setName("latch_loop");
  addCells(db);
  addInstance(db, low, "LATN");
  addInstance(db, high, "LATP");
  addNet(db, "clk", {"clk", low + ":GN", high + ":GN"});
  addNet(db, "low_q", {low + ":Q", high + ":D"});
  addNet(db, "high_q", {high + ":Q", low + ":D"});
  run(db);
  Report report("latch loop " + low + " " + high);
  report.require(cuts(db).size() == 1, "expected one cut");
  for (const auto& arc : db.graph().arcs())
    if (arc.get_is_loop_disable())
      report.require(arc.get_type() == ArcType::kCell && arc.get_source_pin(db.strings()).ends_with(":D"), "the loop was not cut at a latch");
  for (const auto& pin : {low + ":D", high + ":D"})
    report.require(registerArrival(db, pin).has_value(), pin + " has no arrival");
  return report.finish(db);
}

// A real combinational loop next to a clocked path.
bool checkCombinationalLoop()
{
  Database db;
  db.network().setName("combinational_loop");
  addCells(db);
  addInstance(db, "a", "AND2");
  addInstance(db, "b", "AND2");
  addInstance(db, "ff", "DFF");
  addInstance(db, "next", "DFF");
  addNet(db, "clk", {"clk", "ff:CK", "next:CK"});
  addNet(db, "data", {"data", "ff:D"});
  addNet(db, "ff_q", {"ff:Q", "a:C", "b:C"});
  addNet(db, "a_y", {"a:Y", "b:E"});
  addNet(db, "b_y", {"b:Y", "a:E", "next:D"});
  run(db);
  Report report("combinational loop");
  report.require(cuts(db).size() == 1, "expected one cut");
  report.require(registerArrival(db, "next:D").has_value(), "next:D has no arrival");
  return report.finish(db);
}

// A new clock starts at the block boundary. The feedback clock can reach
// gate:Y but cannot cross that boundary to clock the flop.
bool checkClockBoundaryLoop(bool hierarchical)
{
  Database db;
  db.network().setName("clock_boundary_loop");
  addCells(db);
  addInstance(db, "block/ff", "DFF");
  addInstance(db, "gate", "AND2");
  addNet(db, "clk", {"clk", "gate:C"});
  addNet(db, "data", {"data", "block/ff:D"});
  addNet(db, "feedback", {"block/ff:Q", "gate:E"});
  addNet(db, "gated", {"gate:Y", "block/ff:CK"});
  if (hierarchical) {
    db.network().hierarchyIndices()["block/ff"] = 0;
    db.network().hierarchyPins()["block:CK"] = {"block", "CK", PinDirection::kInput, "gated", "", 0, 1, 1};
  }

  auto& clocks = db.sdc().get_clock_map();
  clocks.at("clk").set_source_objects({"clk"});
  const auto add_clock = [&](const std::string& name, const std::string& source, const std::string& object) {
    auto& clock = clocks[name];
    clock = clocks.at("clk");
    clock.set_clock_name(name);
    clock.set_source_list({source});
    clock.set_source_objects({object});
  };
  add_clock("feedback", "block/ff:Q", "block/ff:Q");
  add_clock("boundary", "gate:Y", hierarchical ? "block:CK" : "gate:Y");
  add_clock("shared", "gate:Y", hierarchical ? "block:CK" : "gate:Y");
  run(db);
  Report report(hierarchical ? "hierarchical clock boundary" : "leaf clock boundary");
  auto& ck = db.graph().points().at("block/ff:CK");
  report.require(ck.has_clock_state("boundary"), "flop lost its boundary clock");
  report.require(ck.has_clock_state("shared"), "flop lost the clock sharing the boundary");
  report.require(!ck.has_clock_state("clk"), "upstream clock crossed the boundary");
  report.near(registerArrival(db, "block/ff:Q"), kClockToQ, "boundary clock-to-Q arrival");
  report.require(!ck.has_clock_state("feedback"), "feedback clock crossed the boundary");
  report.require(cuts(db) == std::vector<std::string>{"gate:E -> gate:Y"}, "expected a cut at the gate enable");
  return report.finish(db);
}

}  // namespace

int main()
{
  // Graph vertices are visited in pin-name order. Rename the four cells in
  // every order so that the walk enters the loop at each of them.
  bool ok = true;
  for (const auto& [name, design] : {std::pair{"no feedback", Design::kNoFeedback}, std::pair{"latch gate", Design::kLatchGate},
                                     std::pair{"flop gate", Design::kFlopGate}, std::pair{"gate chain", Design::kGateChain}}) {
    std::string order = "0123";
    do {
      const Names names{std::string(1, order[0]) + "gate", std::string(1, order[1]) + "latch", std::string(1, order[2]) + "ff", std::string(1, order[3]) + "next"};
      ok &= checkGate(std::string(name) + " " + order, names, design);
    } while (std::next_permutation(order.begin(), order.end()));
  }
  ok &= checkLatchLoop("0latch", "1latch");
  ok &= checkLatchLoop("1latch", "0latch");
  ok &= checkCombinationalLoop();
  ok &= checkClockBoundaryLoop(true);
  ok &= checkClockBoundaryLoop(false);
  return ok ? 0 : 1;
}
