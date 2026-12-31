// SPDX-License-Identifier: MulanPSL-2.0
//
// Structured execution trace test for the SDC fidelity harness (plan P1).
//
// Covers the five feasibility fixtures F1-F5 (plan Appendix B.1) and pins the
// two P1 acceptance items:
//   * evaluation mode is the normal mode (not _ignore_unknown_commands), and
//   * the trace distinguishes the three Execution Statuses exactly (F5) with
//     Reason separated from Status (F3/F4), and captures resolved_count (F4).
//
// The Fidelity Verdict axis (PRESERVED/NORMALIZED/LOST/CHANGED/...) is computed
// independently by the Python comparator against the golden oracle (plan P2);
// it is intentionally not asserted here.

#include <chrono>
#include <cstdint>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "SdcCommand.hpp"
#include "SdcTestDesign.hpp"
#include "SdcTraceJson.hpp"
#include "sdc/SdcModelDump.hpp"

using namespace ista;

namespace {

const SdcTraceRecord& recordAt(const SdcTrace& trace, std::size_t index)
{
  require(index < trace.records.size(), "trace has fewer records than expected");
  return trace.records[index];
}

void expectRecord(const SdcTrace& trace, std::size_t index, unsigned line, const std::string& command, const std::string& status, const std::string& reason)
{
  const SdcTraceRecord& record = recordAt(trace, index);
  require(record.line == line, "record " + std::to_string(index) + " line mismatch: got " + std::to_string(record.line) + " want " + std::to_string(line));
  require(record.command == command, "record " + std::to_string(index) + " command mismatch: got '" + record.command + "' want '" + command + "'");
  require(record.execution_status == status,
          "record " + std::to_string(index) + " status mismatch on '" + record.command + "': got " + record.execution_status + " want " + status);
  require(record.reason == reason, "record " + std::to_string(index) + " reason mismatch: got '" + record.reason + "' want '" + reason + "'");
}

// Run a script and return its trace (a copy, so later fixtures cannot mutate it).
SdcTrace run(const std::string& script, bool expect_ok)
{
  SdcCommand& interpreter = SdcCommand::getInst();
  const int status = interpreter.evalString(script);
  require((status == TCL_OK) == expect_ok, std::string("unexpected eval status for: ") + script);
  const SdcTrace& trace = interpreter.getTrace();
  require(trace.mode == std::string(trace_mode::kNormal), "trace must be captured in normal mode, got: " + trace.mode);
  return trace;
}

void testClockRebinding()
{
  auto& db = STADM.getDatabase();
  const auto& clocks = db.sdc().get_clock_map();
  run("create_clock -name root -period 10 [get_ports clk]", true);
  run("create_generated_clock -name G -source [get_pins cdc/source_reg/CK] -divide_by 2 [get_pins cdc/source_reg/Q]", true);
  run("create_generated_clock -name H -source [get_pins cdc/source_reg/Q] -divide_by 3 [get_ports out]", true);
  run("set_clock_transition 0.25 [get_clocks G]", true);
  run("create_clock -name local -period 15 [get_pins cdc/source_reg/CK]", true);
  require(clocks.at("G").get_master_clock_name() == "local" && clocks.at("G").get_period() == 30 && clocks.at("H").get_period() == 90,
          "new clock boundary left stale generated clocks");
  require(!clocks.at("G").get_generated_clock_definition()->master_clock && !clocks.at("G").get_transition_map().empty(), "lost inference or annotation");
  const auto snapshot = dumpSdcModel(db);
  run("create_clock -add -name conflict -period 8 [get_pins cdc/source_reg/CK]", false);
  require(dumpSdcModel(db) == snapshot, "failed ambiguous rebind changed constraints");
  db.sdc().clearConstraints();
  run("create_clock -name root -period 10 [get_ports clk]", true);
  run("create_generated_clock -name G -source [get_pins cdc/source_reg/CK] -master_clock root -divide_by 2 [get_pins cdc/source_reg/Q]", true);
  run("create_clock -name local -period 15 [get_pins cdc/source_reg/CK]", false);
  require(!clocks.contains("local") && clocks.at("G").get_master_clock_name() == "root", "explicit clock silently rebound");
  run("create_clock -name V -period 8", true);
  for (const auto* master : {"V", "root"})
    run(std::string("create_generated_clock -name bad -source [get_ports in] -add -master_clock ") + master + " -divide_by 2 [get_ports out]", false);
  require(!clocks.contains("bad"), "unrelated explicit master accepted");
  db.sdc().clearConstraints();
  run("create_clock -name root -period 10 [get_ports clk]", true);
  run("create_generated_clock -name local -source [get_pins cdc/source_reg/CK] -divide_by 2 [get_pins cdc/source_reg/CK]", true);
  run("create_clock -name root -period 12 [get_ports clk]", true);
  require(clocks.at("local").get_period() == 24, "generated clock masked its own input edge");
  db.sdc().clearConstraints();
}

void testIgnoredTargets()
{
  auto& db = STADM.getDatabase();
  run("create_clock -name V -period 10", true);
  run("create_clock -name M -period 10 [get_ports clk]", true);
  for (const auto* cmd : {"set_clock_transition 0.2", "set_propagated_clock"}) {
    const auto before = dumpSdcModel(db);
    auto trace = run(std::string(cmd) + " [get_clocks V]", true);
    const auto& row = recordAt(trace, 0);
    require(row.execution_status == trace_status::kIgnored && row.reason == "VIRTUAL_CLOCK" && row.resolved_count < 0 && dumpSdcModel(db) == before,
            "virtual-only command marked applied or empty");
    trace = run(std::string(cmd) + " [get_clocks {M V}]", true);
    require(recordAt(trace, 0).execution_status == trace_status::kApplied && dumpSdcModel(db) != before, "mixed clock command lost valid targets");
  }
  const auto units = run("set_units -capacitance 0.5pF", true);
  expectRecord(units, 0, 1, "set_units", trace_status::kIgnored, trace_reason::kUnitMismatch);
  require(std::string(Tcl_GetStringResult(SdcCommand::getInst().getInterp())) == "0", "unit mismatch changed Tcl result");
  const auto ignored = run("set_false_path -from [get_pins cdc/source_reg/Q]", true);
  expectRecord(ignored, 0, 1, "set_false_path", trace_status::kIgnored, "INVALID_STARTPOINT");
  require(recordAt(ignored, 0).resolved_count < 0 && db.sdc().get_path_exception_list().empty(), "invalid startpoint became a wildcard");
  const auto mixed = run("set_false_path -from [list [get_ports in] [get_pins cdc/source_reg/Q]]", true);
  require(recordAt(mixed, 0).execution_status == trace_status::kApplied && db.sdc().get_path_exception_list().size() == 1, "mixed startpoints ignored");
  db.sdc().clearConstraints();
}

void testClockSelection()
{
  auto& clocks = STADM.getDatabase().sdc().get_clock_map();
  run("create_clock -name virtual_only -period 10", true);
  const auto command = "create_generated_clock -name bad -source [get_ports in] -divide_by 2 [get_ports out]";
  run(command, false);
  require(!clocks.contains("bad"), "unrelated virtual master was accepted");
  clocks.clear();
  run("create_clock -name root -period 10 [get_ports clk]", true);
  run(command, false);
  require(!clocks.contains("bad"), "unconnected physical master was accepted");
  run("create_generated_clock -name bad -source [get_ports in] -master_clock root -divide_by 2 [get_ports out]", false);
  require(!clocks.contains("bad"), "explicit master bypassed source connectivity");
  run("create_clock -name other_root -period 12 [get_ports in]", true);
  run("create_generated_clock -name bad -source [get_ports in] -master_clock root -divide_by 2 [get_ports out]", false);
  require(!clocks.contains("bad"), "explicit master replaced the actual source clock");
  run("create_clock -name virtual_only -period 10", true);
  run("create_generated_clock -name G -source [get_pins cdc/source_reg/CK] -divide_by 2 [get_ports out]", true);
  require(clocks.at("G").get_master_clock_name() == "root", "connected master not found");
  run("create_clock -add -name other -period 11 [get_ports clk]", false);
  require(!clocks.contains("other") && clocks.at("G").get_period() == 20, "ambiguous upstream clock was published");
  STADM.getDatabase().sdc().clearConstraints();
  run("create_clock -name root -period 10 [get_ports clk]", true);
  run("create_clock -add -name other -period 11 [get_ports clk]", true);
  run("create_generated_clock -name ambiguous -source [get_pins cdc/source_reg/CK] -divide_by 2 [get_ports out]", false);
  require(!clocks.contains("ambiguous"), "ambiguous master selected");
  run("create_generated_clock -name explicit_choice -add -master_clock other -source [get_pins cdc/source_reg/CK] -divide_by 2 [get_ports out]", true);
  require(clocks.at("explicit_choice").get_period() == 22, "explicit master lost");
  for (const auto* script :
       {"create_clock -name bad -period 10 [get_ports missing]", "create_generated_clock -name bad -source [get_ports missing] -divide_by 2 [get_ports out]",
        "create_generated_clock -name bad -source [get_ports clk] -divide_by 2 [get_ports missing]"}) {
    const auto trace = run(script, false);
    require(recordAt(trace, 0).reason == trace_reason::kEmptyMatch && recordAt(trace, 0).resolved_count == 0, "empty clock selector lost");
  }
  clocks.clear();
}

void testIgnoredExceptions()
{
  for (const auto* script : {"set_false_path -from [get_ports missing]", "set_multicycle_path 2 -to [get_ports missing]",
                             "set_min_delay 1 -through [get_pins missing]", "set_max_delay 1 -to {}", "reset_path -to {}"}) {
    const auto trace = run(script, true);
    const auto& row = recordAt(trace, 0);
    require(row.execution_status == trace_status::kIgnored && row.reason == trace_reason::kEmptyMatch && row.resolved_count == 0 && row.error.empty(),
            "empty path selector reported as applied");
    require(std::string(Tcl_GetStringResult(SdcCommand::getInst().getInterp())) == "1", "ignored selector changed Tcl result");
  }
  const auto nested = run("if {1} {set_false_path -from {}}\nset x 1", true);
  expectRecord(nested, 0, 1, "if", trace_status::kApplied, trace_reason::kNone);
  expectRecord(nested, 1, 2, "set", trace_status::kApplied, trace_reason::kNone);
  require(STADM.getDatabase().sdc().get_path_exception_list().empty(), "ignored selector created a constraint");
}

// F1 - generated clock: two commands applied, master + divide ratio retained.
void testGeneratedClock()
{
  const SdcTrace trace = run(
      "create_clock -name master_clk -period 10 [get_ports clk]\n"
      "create_generated_clock -name div2 -source [get_ports clk] -master_clock master_clk -divide_by 2 [get_pins cdc/source_reg/CK]",
      true);
  require(trace.records.size() == 2, "F1 must produce two records");
  expectRecord(trace, 0, 1, "create_clock", trace_status::kApplied, trace_reason::kNone);
  expectRecord(trace, 1, 2, "create_generated_clock", trace_status::kApplied, trace_reason::kNone);
  require(!trace.aborted, "F1 must not abort");

  const auto& clocks = STADM.getDatabase().sdc().get_clock_map();
  const auto it = clocks.find("div2");
  require(it != clocks.end(), "F1 generated clock div2 must be retained");
  require(it->second.get_is_generated(), "div2 must be marked generated");
  require(it->second.get_master_clock_name() == "master_clk", "div2 master must be master_clk");
  const auto& definition = it->second.get_generated_clock_definition();
  require(definition.has_value() && definition->divide_by.has_value(), "div2 must retain a divide_by");
  require(definition->divide_by.value() == 2.0, "div2 divide_by must be 2");
}

// F2 - multicycle: setup and hold multipliers retained. Uses the two-command
// form because iSTA accepts a single positional multiplier per command.
void testMulticycle()
{
  const SdcTrace trace = run(
      "set_multicycle_path -setup 2 -from [get_clocks master_clk] -to [get_clocks div2]\n"
      "set_multicycle_path -hold 1 -from [get_clocks master_clk] -to [get_clocks div2]",
      true);
  require(trace.records.size() == 2, "F2 must produce two records");
  expectRecord(trace, 0, 1, "set_multicycle_path", trace_status::kApplied, trace_reason::kNone);
  expectRecord(trace, 1, 2, "set_multicycle_path", trace_status::kApplied, trace_reason::kNone);

  bool saw_setup_two = false;
  bool saw_hold_one = false;
  for (const auto& exception : STADM.getDatabase().sdc().get_path_exception_list()) {
    if (exception.get_setup_multiplier().value_or(-1) == 2)
      saw_setup_two = true;
    if (exception.get_hold_multiplier().value_or(-1) == 1)
      saw_hold_one = true;
  }
  require(saw_setup_two, "F2 must retain a setup multicycle multiplier of 2");
  require(saw_hold_one, "F2 must retain a hold multicycle multiplier of 1");
}

// F3 - unsupported command: rejected with NO_HANDLER, not silently dropped.
void testUnsupportedCommand()
{
  const SdcTrace trace = run("unknown_sdc_command", false);
  require(trace.records.size() == 1, "F3 must produce exactly one record");
  expectRecord(trace, 0, 1, "unknown_sdc_command", trace_status::kRejected, trace_reason::kNoHandler);
  require(trace.aborted, "F3 must abort");
  require(!recordAt(trace, 0).error.empty(), "F3 must record the error message");

  // The error is also surfaced through the structured error accumulator.
  const auto& errors = SdcCommand::getInst().getErrors();
  require(errors.size() == 1, "F3 must record exactly one structured error");
}

// F4 - empty selector: rejected with EMPTY_MATCH and resolved_count 0. The
// -clock points at an existing clock so the empty PORTS selector is what
// rejects the command (verdict NOT_CHECKED is computed by the comparator).
void testEmptySelector()
{
  const auto removal = run("remove_propagated_clock [get_clocks does_not_exist]", false);
  expectRecord(removal, 0, 1, "remove_propagated_clock", trace_status::kRejected, trace_reason::kEmptyMatch);
  require(recordAt(removal, 0).resolved_count == 0, "empty removal did not record zero matches");
  const SdcTrace trace = run("set_input_delay 0.5 -clock master_clk [get_ports does_not_exist]", false);
  require(trace.records.size() == 1, "F4 must produce exactly one record");
  expectRecord(trace, 0, 1, "set_input_delay", trace_status::kRejected, trace_reason::kEmptyMatch);
  require(recordAt(trace, 0).resolved_count == 0, "F4 must record resolved_count 0, got " + std::to_string(recordAt(trace, 0).resolved_count));
}

// F5 - partial application: three commands, the exact three-status attribution.
// Verified against SdcCommand.cpp abort-on-first-error (return TCL_ERROR).
void testPartialApplication()
{
  const SdcTrace trace = run(
      "set_load 0.4 [get_ports out]\n"
      "unknown_sdc_command\n"
      "set_load 0.8 [get_ports another_out]",
      false);
  require(trace.records.size() == 3, "F5 must produce exactly three records");
  expectRecord(trace, 0, 1, "set_load", trace_status::kApplied, trace_reason::kNone);
  expectRecord(trace, 1, 2, "unknown_sdc_command", trace_status::kRejected, trace_reason::kNoHandler);
  expectRecord(trace, 2, 3, "set_load", trace_status::kNotExecuted, trace_reason::kNone);
  require(trace.aborted, "F5 must abort after the failing command");
}

// Model dump: the retained model projected to JSON (plan P1). Verifies the
// facts the golden comparator will rely on: clocks, generated-clock definition,
// and multicycle multipliers survive into the structured dump.
void testModelDump()
{
  const nlohmann::json model = dumpSdcModel(STADM.getDatabase());

  // Clocks: the master and the generated div2 with divide_by 2.
  const auto& clocks = model.at("clocks");
  require(clocks.contains("master_clk") && clocks.contains("div2"), "model dump must retain both clocks");
  require(clocks.at("div2").at("is_generated").get<bool>(), "div2 must be marked generated in the dump");
  require(clocks.at("div2").at("master_clock").get<std::string>() == "master_clk", "div2 master must be master_clk in the dump");
  require(clocks.at("div2").at("generated").at("divide_by").get<double>() == 2.0, "div2 divide_by must be 2 in the dump");

  // Path exceptions: setup mult 2 and hold mult 1 survive as multipliers.
  bool saw_setup_two = false;
  bool saw_hold_one = false;
  for (const auto& exception : model.at("path_exceptions")) {
    if (exception.at("type").get<std::string>() != "multicycle")
      continue;
    if (!exception.at("setup_multiplier").is_null() && exception.at("setup_multiplier").get<int>() == 2)
      saw_setup_two = true;
    if (!exception.at("hold_multiplier").is_null() && exception.at("hold_multiplier").get<int>() == 1)
      saw_hold_one = true;
  }
  require(saw_setup_two, "model dump must retain a setup multicycle multiplier of 2");
  require(saw_hold_one, "model dump must retain a hold multicycle multiplier of 1");

  // Units are present so the consumer can interpret magnitudes.
  require(model.at("units").contains("time_in_ns") && model.at("units").contains("cap_in_pf"), "model dump must carry units");

  // The dump must be valid, re-serialisable JSON (the Python side parses it).
  const std::string serialized = model.dump();
  require(!serialized.empty() && nlohmann::json::parse(serialized) == model, "model dump must round-trip through JSON");
}

void testRetainedSemantics()
{
  Database database;
  auto& clock = database.sdc().get_clock_map()["generated"];
  clock.set_master_clock_name("master");
  clock.set_source_objects({"block:CK"});
  clock.set_is_propagated(true);
  clock.set_network_latency(AnalysisType::kMax, TransType::kFall, 0.0);
  GeneratedClockDefinition definition;
  definition.edges = {1., 3., 5.};
  definition.edge_shifts = {0., 0.25, 0.};
  definition.preinvert = true;
  clock.set_generated_clock_definition(definition);
  auto& exception = database.sdc().get_path_exception_list().emplace_back();
  exception.set_type(TimingExceptionType::kMulticycle);
  exception.set_setup_multiplier(3);
  exception.set_setup_use_end_clock(false);
  exception.set_hold_use_end_clock(true);
  exception.set_from_trans_type(TransType::kRise);
  exception.set_to_trans_type(TransType::kFall);

  auto& input = database.sdc().get_port_constraint_map()["in"];
  input.set_input_transition(AnalysisType::kMin, TransType::kFall, 0.25);
  TimingDrivingCell driver;
  driver.set_cell_name("BUF");
  input.set_driving_cell(AnalysisType::kMax, TransType::kRise, driver);
  const auto model = dumpSdcModel(database);
  const auto& port = model.at("port_constraints").at("in");
  require(port.at("input_transitions").at("min").at("fall") == 0.25, "fall transition lost");
  require(port.at("driving_cells").at(0).at("cell") == "BUF", "driving cell lost");
  const auto& kept = model.at("clocks").at("generated");
  require(kept.at("source_objects").at(0) == "block:CK" && kept.at("propagated") == true, "clock boundary lost");
  const auto& latency = kept.at("network_latency").at("max");
  require(latency.at("fall") == 0.0 && !latency.contains("rise"), "explicit zero and unset latency were conflated");
  const auto& generated = kept.at("generated");
  require(generated.at("preinvert") == true && generated.at("edges") == *definition.edges && generated.at("edge_shifts") == *definition.edge_shifts,
          "generated clock edge mapping lost");
  require(generated.at("duty_cycle").is_null(), "missing duty cycle acquired a value");
  const auto& path = model.at("path_exceptions").at(0);
  require(path.at("setup_use_end_clock") == false && path.at("hold_use_end_clock") == true, "multicycle clock selection lost");
  require(path.at("from_trans") == "rise" && path.at("to_trans") == "fall", "exception edge selection lost");
}

// Trace JSON: the projection the Python harness parses (plan P2). Asserts the
// two facts a consumer must not confuse - mode is normal, and resolved_count
// distinguishes "captured 0" (EMPTY_MATCH) from "not captured" (null).
void testTraceJson()
{
  const SdcTrace trace = run("set_input_delay 0.5 -clock master_clk [get_ports does_not_exist]", false);
  const nlohmann::json json = traceToJson(trace);

  require(json.at("mode").get<std::string>() == std::string(trace_mode::kNormal), "trace JSON must record normal mode");
  require(json.at("aborted").get<bool>(), "trace JSON must record the abort");
  require(json.at("records").size() == 1, "trace JSON must carry one record");

  const auto& record = json.at("records").front();
  require(record.at("execution_status").get<std::string>() == trace_status::kRejected, "trace JSON must carry REJECTED");
  require(record.at("reason").get<std::string>() == trace_reason::kEmptyMatch, "trace JSON must carry EMPTY_MATCH");
  require(!record.at("resolved_count").is_null() && record.at("resolved_count").get<long>() == 0, "trace JSON must carry resolved_count 0, not null");

  // A command that did resolve a selector publishes its real count. Hold the
  // document in a local so the reference below does not dangle on a temporary.
  const SdcTrace applied = run("set_load 0.4 [get_ports out]", true);
  const nlohmann::json applied_json = traceToJson(applied);
  const auto& applied_record = applied_json.at("records").front();
  require(applied_record.at("resolved_count").get<long>() == 1, "a proven single selector must serialise its count");
  require(applied_record.at("resolved_objects").get<std::vector<std::string>>() == std::vector<std::string>{"out"},
          "a proven selector must serialise its object");
  require(applied_record.at("resolution_attribution") == trace_attribution::kProven, "a proven selector must serialise its attribution");
  require(applied_record.at("reason").get<std::string>().empty(), "an APPLIED record must carry no reason");

  const std::string serialized = traceToJson(trace).dump();
  require(nlohmann::json::parse(serialized) == traceToJson(trace), "trace JSON must round-trip");
}

// Evaluate a script through the real loader path (a file), which is where the
// trace is produced in anger. Returns the trace and leaves the interpreter's
// result code in `code`.

// A one-line rendering of the structured errors, so two runs can be compared
// without depending on pointer identity or insertion order beyond the list's.
std::string describeErrors(const std::vector<SdcError>& errors)
{
  std::string text;
  for (const SdcError& error : errors)
    text += std::to_string(error.line_number) + ":" + error.message + ";";
  return text;
}

SdcTrace runFile(const std::string& script, int* code = nullptr)
{
  const std::string path = "sdc_trace_case.sdc";
  std::ofstream out(path);
  out << script;
  out.close();
  SdcCommand& interpreter = SdcCommand::getInst();
  const int status = interpreter.evalScriptFile(path);
  if (code != nullptr)
    *code = status;
  const SdcTrace trace = interpreter.getTrace();
  return trace;
}

// F6 - a false conditional branch. The body is not a top-level command, so the
// trace claims nothing about it: no record, and therefore no false APPLIED.
// What it does claim is that the `if` itself ran and the command after it ran.
void testFalseIfBranch()
{
  const SdcTrace trace = runFile("if {0} { set_load 0.4 [get_ports out] }\nset_load 0.8 [get_ports in]\n");
  require(trace.records.size() == 2, "a skipped branch must not add a record");
  expectRecord(trace, 0, 1, "if", trace_status::kApplied, trace_reason::kNone);
  expectRecord(trace, 1, 2, "set_load", trace_status::kApplied, trace_reason::kNone);
  require(!trace.aborted, "a false branch is not a failure");
}

// F7 - `return` ends the file while leaving the load reporting success. The
// commands after it never ran, so they must not be APPLIED; nothing shows
// whether the `return` itself fired, so they are UNKNOWN, not NOT_EXECUTED.
void testReturnStopsTheFile()
{
  const SdcTrace trace = runFile("set_load 0.4 [get_ports out]\nreturn\nset_load 0.8 [get_ports in]\n");
  require(trace.records.size() == 3, "three commands must be recorded");
  expectRecord(trace, 0, 1, "set_load", trace_status::kApplied, trace_reason::kNone);
  expectRecord(trace, 1, 2, "return", trace_status::kApplied, trace_reason::kNone);
  const SdcTraceRecord& after = recordAt(trace, 2);
  require(after.line == 3 && after.command == "set_load", "the command after return must be located");
  require(after.execution_status == trace_status::kUnknown, "a command after return must not be APPLIED, got " + after.execution_status);
  require(after.uncertainty == trace_uncertainty::kPossibleEarlyStop, "the uncertainty must say why, got " + after.uncertainty);
  require(!trace.aborted, "return is not a failure");
}

void testReturnCompletion()
{
  const auto failure = run("return -code error boom\nset unreachable 1", false);
  expectRecord(failure, 0, 1, "return", trace_status::kRejected, trace_reason::kExecutionError);
  require(failure.aborted && recordAt(failure, 0).error == "boom" && recordAt(failure, 1).execution_status == trace_status::kNotExecuted,
          "return error lost the final Tcl result");
  std::ofstream("return_error.sdc") << "return -code error nested\nset unreachable 1\n";
  int code = TCL_OK;
  const auto nested = runFile("source return_error.sdc\nset unreachable 2\n", &code);
  require(code == TCL_ERROR && nested.aborted, "nested return error was swallowed");
  expectRecord(nested, 1, 1, "return", trace_status::kRejected, trace_reason::kExecutionError);
  require(recordAt(nested, 1).error == "nested" && recordAt(nested, 2).execution_status == trace_status::kNotExecuted
              && recordAt(nested, 3).execution_status == trace_status::kNotExecuted,
          "nested return error attributed to wrong scope");
  const auto caught = run("catch {source return_error.sdc} detail\nset after 1", true);
  expectRecord(caught, 0, 1, "catch", trace_status::kApplied, trace_reason::kNone);
  expectRecord(caught, 1, 2, "set", trace_status::kApplied, trace_reason::kNone);
  require(!caught.aborted, "caught failure escaped its Tcl scope");
  const auto successful = run("return -code ok done", true);
  expectRecord(successful, 0, 1, "return", trace_status::kApplied, trace_reason::kNone);
  for (const auto* command : {"break", "continue"}) {
    const auto trace = run(command, false);
    require(!recordAt(trace, 0).error.empty() && recordAt(trace, 0).error == Tcl_GetStringResult(SdcCommand::getInst().getInterp()),
            "lost Tcl control flow diagnostic");
  }
}

void testThroughSelectors()
{
  auto& db = STADM.getDatabase();
  run("create_clock -name clk -period 10 [get_ports clk]", true);
  run("set_false_path -from [get_clocks clk] -through clk", true);
  const auto& through = db.sdc().get_path_exception_list().back().get_through_list().front();
  require(through.get_objects().contains({ExceptionObjectType::kPort, "clk"}) && !through.get_objects().contains({ExceptionObjectType::kClock, "clk"}),
          "bare through lost its port or included a clock");
  const auto before = dumpSdcModel(db);
  for (const auto* cmd : {"set_false_path -through [get_clocks clk]", "set_multicycle_path 2 -rise_through [get_clocks clk]",
                          "reset_path -fall_through [get_clocks clk]", "set_max_delay 2 -through [list [get_ports in] [get_clocks clk]]"}) {
    const auto trace = run(cmd, false);
    require(recordAt(trace, 0).execution_status == trace_status::kRejected && dumpSdcModel(db) == before, "invalid through changed constraints");
  }
  db.sdc().clearConstraints();
}

void testExecutionBoundaries()
{
  for (const auto* group : {"{}", "[get_clocks missing]"}) {
    const auto before = STADM.getDatabase().sdc().get_clock_group_list().size();
    const auto rejected = run(std::string("set_clock_groups -asynchronous -group [get_clocks master_clk] -group ") + group, false);
    expectRecord(rejected, 0, 1, "set_clock_groups", trace_status::kRejected, trace_reason::kEmptyMatch);
    require(STADM.getDatabase().sdc().get_clock_group_list().size() == before, "partial group survived rejection");
    require(recordAt(rejected, 0).resolved_count == 0, "empty clock group lost its selector count");
  }
  const auto multiple = runFile("set_input_delay 0.5 -clock [get_clocks master_clk] [get_ports missing]\n");
  expectRecord(multiple, 0, 1, "set_input_delay", trace_status::kRejected, trace_reason::kEmptyMatch);
  require(recordAt(multiple, 0).resolved_count == 0, "a rejected empty match must record the captured zero");
  const auto& rows = recordAt(multiple, 0).selector_resolutions;
  require(rows.size() == 2 && rows[1].resolved_count == 0, "the failed port selection must stay visible on its own row");
  const auto spoof = runFile("error {invalid command name fake}\n");
  expectRecord(spoof, 0, 1, "error", trace_status::kRejected, trace_reason::kExecutionError);
  const auto option = runFile("create_clock -period\n");
  expectRecord(option, 0, 1, "create_clock", trace_status::kRejected, trace_reason::kOptionUnsupported);
  const auto caught = runFile("catch {set_load 0.2 [get_ports missing]}\nerror {requires a non-empty collection}\n");
  expectRecord(caught, 1, 2, "error", trace_status::kRejected, trace_reason::kExecutionError);
  require(recordAt(caught, 1).resolved_count == -1, "caught selector escaped its command");
  std::ofstream("empty.sdc") << "set_input_delay 0.5 -clock master_clk [get_ports missing]\n";
  const auto nested = runFile("source empty.sdc\n");
  expectRecord(nested, 1, 1, "set_input_delay", trace_status::kRejected, trace_reason::kEmptyMatch);
  require(recordAt(nested, 1).resolved_count == 0 && recordAt(nested, 0).resolved_count == -1, "source inherited child selector");
  const auto failure = runFile("error boom\n");
  expectRecord(failure, 0, 1, "error", trace_status::kRejected, trace_reason::kExecutionError);
  std::ofstream("unreached.sdc") << "set x {";
  int code = TCL_ERROR;
  const auto early = runFile("return\nsource unreached.sdc\n", &code);
  require(code == TCL_OK && !early.aborted && early.records.size() == 2, "unexecuted source changed the trace");
  const auto dynamic = runFile("set stop [join {ret urn} {}]\n$stop\nset skipped 1\n");
  require(recordAt(dynamic, 2).execution_status != trace_status::kApplied, "computed return did not stop trace");
  const auto comments = runFile("# heading\n\n  set a 1\nunknown_sdc_command\n");
  expectRecord(comments, 0, 3, "set", trace_status::kApplied, trace_reason::kNone);
  require(recordAt(comments, 0).source_offset == 13, "offset includes leading trivia");
  expectRecord(comments, 1, 4, "unknown_sdc_command", trace_status::kRejected, trace_reason::kNoHandler);
  std::ofstream("guard.sdc") << "if {[info exists loaded]} {return}\nset loaded 1\nsource guard.sdc\n";
  const auto guarded = runFile("set nested guard.sdc\nsource $nested\nset after 1\n", &code);
  require(code == TCL_OK && !guarded.aborted && guarded.records.size() == 9, "guarded source was not traced in execution order");
  expectRecord(guarded, 8, 3, "set", trace_status::kApplied, trace_reason::kNone);
  const auto malformed = runFile("unknown_sdc_command\nset x {\n");
  expectRecord(malformed, 0, 1, "unknown_sdc_command", trace_status::kRejected, trace_reason::kNoHandler);
}

// F8 - two commands on one line, the first failing. Tcl reports a line, not a
// command, so the trace must not guess which one failed: it locates both by
// ordinal and offset and leaves both UNKNOWN.
void testSameLineFailureIsNotGuessed()
{
  const SdcTrace trace = runFile("set_load 0.4 [get_ports out]\nunknown_sdc_command; set_load 0.8 [get_ports in]\n", nullptr);
  require(trace.aborted, "an unknown command must abort");
  require(trace.records.size() == 3, "three commands must be recorded");
  expectRecord(trace, 0, 1, "set_load", trace_status::kApplied, trace_reason::kNone);
  const SdcTraceRecord& bad = recordAt(trace, 1);
  const SdcTraceRecord& after = recordAt(trace, 2);
  require(bad.ordinal == 2 && after.ordinal == 3, "ordinals must separate the two commands on one line");
  require(bad.source_offset != after.source_offset, "offsets must separate the two commands on one line");
  require(bad.line == 2 && after.line == 2, "both commands share the reported line");
  require(bad.execution_status == trace_status::kUnknown && after.execution_status == trace_status::kUnknown,
          "an ambiguous same-line failure must not be attributed");
  require(bad.uncertainty == trace_uncertainty::kSameLineAmbiguity, "the uncertainty must say why, got " + bad.uncertainty);
  require(after.uncertainty == trace_uncertainty::kSameLineAmbiguity, "the uncertainty must say why, got " + after.uncertainty);
}

// F9 - a nested `source`. The nested commands keep their own file name and line,
// and the flat order is the execution order Tcl follows.
void testNestedSourceKeepsItsOwnCoordinates()
{
  {
    std::ofstream nested("sdc_trace_nested.sdc");
    nested << "set_load 0.4 [get_ports out]\n";
    nested.close();
  }
  const SdcTrace trace = runFile("set_load 0.2 [get_ports reset]\nsource sdc_trace_nested.sdc\nset_load 0.8 [get_ports in]\n");
  require(trace.records.size() == 4, "the nested command must be recorded alongside the outer ones");
  const SdcTraceRecord& nested_command = recordAt(trace, 2);
  require(nested_command.source_file.find("sdc_trace_nested.sdc") != std::string::npos,
          "a nested command must keep its own source file, got " + nested_command.source_file);
  require(nested_command.line == 1, "a nested command must be numbered within its own file");
  require(nested_command.ordinal == 1, "a nested command must be numbered within its own file");
  expectRecord(trace, 0, 1, "set_load", trace_status::kApplied, trace_reason::kNone);
  require(recordAt(trace, 3).command == "set_load" && recordAt(trace, 3).line == 3, "outer commands keep outer coordinates");
}

// F10 - a failing nested `source`. The error is in the nested file, so the outer
// commands after the `source` provably never ran, and the nested ones before the
// failure provably did.
void testNestedSourceFailureIsAttributedInOrder()
{
  {
    std::ofstream nested("sdc_trace_nested.sdc");
    nested << "set_load 0.4 [get_ports out]\nunknown_nested_command\nset_load 0.5 [get_ports in]\n";
    nested.close();
  }
  const SdcTrace trace = runFile("set_load 0.2 [get_ports reset]\nsource sdc_trace_nested.sdc\nset_load 0.8 [get_ports in]\n", nullptr);
  require(trace.aborted, "a failing nested command must abort the load");
  // The source callback sees the child error before Tcl restores the parent line.
  require(recordAt(trace, 1).execution_status == trace_status::kRejected, "source should propagate the nested failure");
  expectRecord(trace, 2, 1, "set_load", trace_status::kApplied, trace_reason::kNone);
  expectRecord(trace, 3, 2, "unknown_nested_command", trace_status::kRejected, trace_reason::kNoHandler);
  require(recordAt(trace, 0).execution_status == trace_status::kApplied, "the command before the failure provably ran");
  require(recordAt(trace, 4).execution_status == trace_status::kNotExecuted, "the rest of the nested file never ran");
  require(recordAt(trace, 5).execution_status == trace_status::kNotExecuted, "the outer command after source never ran");
}

// F11 - the trace is observability, not behaviour. The same script must produce
// the same Tcl return code, the same interpreter result, the same structured
// errors and the same retained model whether the trace is on or off. Anything
// else means rebuilding the trace is reaching into the evaluation it describes.
void testTraceChangesNothingForCallers()
{
  struct Case
  {
    const char* script;
  };
  const Case cases[] = {
      {"set_load 0.4 [get_ports out]"},
      {"set_load 0.4 [get_ports out]\nset_load 0.8 [get_ports in]\n"},
      {"unknown_sdc_command"},
      {"return -code error boom"},
      {"break"},
      {"set_false_path -from [get_ports missing]"},
      {"set_input_delay 0.5 -clock master_clk [get_ports does_not_exist]"},
      {"set_load 0.4 [get_ports out]; set_load 0.5 [get_ports in]"},
      {"if {0} { set_load 0.4 [get_ports out] }\nreturn\nset_load 0.8 [get_ports in]\n"},
  };

  for (const Case& item : cases) {
    SdcCommand& interpreter = SdcCommand::getInst();

    SdcCommand::setTraceEnabled(true);
    interpreter.evalString(item.script);
    const int on_code = interpreter.evalString(item.script);
    const std::string on_result = Tcl_GetStringResult(interpreter.getInterp());
    const std::string on_errors = describeErrors(interpreter.getErrors());
    const std::string on_model = dumpSdcModel(STADM.getDatabase()).dump();

    SdcCommand::setTraceEnabled(false);
    interpreter.evalString(item.script);
    const int off_code = interpreter.evalString(item.script);
    require(!interpreter.getTrace().enabled && interpreter.getTrace().records.empty(), "disabled trace retained a prior evaluation");
    const std::string off_result = Tcl_GetStringResult(interpreter.getInterp());
    const std::string off_errors = describeErrors(interpreter.getErrors());
    const std::string off_model = dumpSdcModel(STADM.getDatabase()).dump();
    SdcCommand::setTraceEnabled(true);

    require(on_code == off_code, std::string("trace changed the Tcl return code for: ") + item.script);
    require(on_result == off_result, std::string("trace changed the interpreter result for: ") + item.script);
    require(on_errors == off_errors, std::string("trace changed the structured errors for: ") + item.script);
    require(on_model == off_model, std::string("trace changed the retained model for: ") + item.script);
    require(interpreter.getTrace().mode == std::string(trace_mode::kNormal), "the trace must come back on");
  }
}

// F12 - the cost of the trace, measured rather than asserted by taste. The
// numbers are printed so the budget can be agreed on evidence; the assertion is
// only that the trace does not blow the load up.
void testTraceOverheadIsMeasured()
{
  std::string script;
  for (int index = 0; index < 40; ++index)
    script += "set_load 0." + std::to_string(1 + index % 9) + " [get_ports in]\n";

  const int rounds = 40;
  SdcCommand& interpreter = SdcCommand::getInst();

  auto measure = [&](bool enabled) {
    SdcCommand::setTraceEnabled(enabled);
    interpreter.evalString(script);  // warm the loader and the model
    const auto start = std::chrono::steady_clock::now();
    for (int round = 0; round < rounds; ++round)
      interpreter.evalString(script);
    const auto stop = std::chrono::steady_clock::now();
    SdcCommand::setTraceEnabled(true);
    return std::chrono::duration<double, std::milli>(stop - start).count() / rounds;
  };

  const double off_ms = measure(false);
  const double on_ms = measure(true);
  const double overhead = off_ms > 0.0 ? (on_ms - off_ms) / off_ms * 100.0 : 0.0;
  std::fprintf(stderr, "  [perf] %d commands per load: trace off %.3f ms, on %.3f ms, overhead %+.1f%%\n", 40, off_ms, on_ms, overhead);
  require(on_ms < off_ms * 4.0 + 5.0, "the trace must not dominate the cost of loading");
}

}  // namespace

int main()
{
  Logger::initInst();
  DataManager::initInst();
  SdcCommand::initInst();
  sdc::registerSdcCommands(SdcCommand::getInst());
  int status = 0;
  try {
    require(!SdcCommand::isTraceEnabled(), "tracing must be opt-in");
    SdcCommand::setTraceEnabled(true);
    buildDesign();
    testReturnCompletion();
    testThroughSelectors();
    testClockRebinding();
    testIgnoredTargets();
    testClockSelection();
    testIgnoredExceptions();
    testGeneratedClock();
    testMulticycle();
    testUnsupportedCommand();
    testEmptySelector();
    testPartialApplication();
    testModelDump();
    testRetainedSemantics();
    testTraceJson();
    testFalseIfBranch();
    testReturnStopsTheFile();
    testExecutionBoundaries();
    testSameLineFailureIsNotGuessed();
    testNestedSourceKeepsItsOwnCoordinates();
    testNestedSourceFailureIsAttributedInOrder();
    testTraceChangesNothingForCallers();
    testTraceOverheadIsMeasured();
    STALOG.info(Loc::current(), "SDC trace tests passed (F1-F12: attribution, uncertainty, compatibility, overhead)");
  } catch (const std::exception& error) {
    STALOG.warn(Loc::current(), error.what());
    status = 1;
  }
  SdcCommand::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
  return status;
}
