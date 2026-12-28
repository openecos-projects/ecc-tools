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

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "SdcCommand.hpp"
#include "SdcTraceJson.hpp"
#include "sdc/SdcModelDump.hpp"
#include "SdcTestDesign.hpp"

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
          "record " + std::to_string(index) + " status mismatch: got " + record.execution_status + " want " + status);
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

// F1 - generated clock: two commands applied, master + divide ratio retained.
void testGeneratedClock()
{
  const SdcTrace trace = run("create_clock -name master_clk -period 10 [get_ports clk]\n"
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
  const SdcTrace trace = run("set_multicycle_path -setup 2 -from [get_clocks master_clk] -to [get_clocks div2]\n"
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
  const SdcTrace trace = run("set_input_delay 0.5 -clock master_clk [get_ports does_not_exist]", false);
  require(trace.records.size() == 1, "F4 must produce exactly one record");
  expectRecord(trace, 0, 1, "set_input_delay", trace_status::kRejected, trace_reason::kEmptyMatch);
  require(recordAt(trace, 0).resolved_count == 0, "F4 must record resolved_count 0, got " + std::to_string(recordAt(trace, 0).resolved_count));
}

// F5 - partial application: three commands, the exact three-status attribution.
// Verified against SdcCommand.cpp abort-on-first-error (return TCL_ERROR).
void testPartialApplication()
{
  const SdcTrace trace = run("set_load 0.4 [get_ports out]\n"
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
  require(!record.at("resolved_count").is_null() && record.at("resolved_count").get<long>() == 0,
          "trace JSON must carry resolved_count 0, not null");

  // A command that never resolved a selector keeps resolved_count null so a
  // stale count cannot be read as a real one. Hold the document in a local so
  // the reference below does not dangle on a temporary.
  const SdcTrace applied = run("set_load 0.4 [get_ports out]", true);
  const nlohmann::json applied_json = traceToJson(applied);
  const auto& applied_record = applied_json.at("records").front();
  require(applied_record.at("resolved_count").is_null(), "unresolved selectors must serialise as null");
  require(applied_record.at("reason").get<std::string>().empty(), "an APPLIED record must carry no reason");

  const std::string serialized = traceToJson(trace).dump();
  require(nlohmann::json::parse(serialized) == traceToJson(trace), "trace JSON must round-trip");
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
    buildDesign();
    testGeneratedClock();
    testMulticycle();
    testUnsupportedCommand();
    testEmptySelector();
    testPartialApplication();
    testModelDump();
    testTraceJson();
    STALOG.info(Loc::current(), "SDC trace tests passed (F1-F5)");
  } catch (const std::exception& error) {
    STALOG.warn(Loc::current(), error.what());
    status = 1;
  }
  SdcCommand::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
  return status;
}
