// SPDX-License-Identifier: MulanPSL-2.0

#include <fstream>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "SdcCommand.hpp"
#include "SdcTestDesign.hpp"
#include "SdcTraceJson.hpp"

using namespace ista;

namespace {

const SdcTraceRecord& command(const SdcTrace& trace, const std::string& name, std::size_t occurrence = 0)
{
  std::size_t seen = 0;
  for (const SdcTraceRecord& record : trace.records) {
    if (record.command != name)
      continue;
    if (seen == occurrence)
      return record;
    ++seen;
  }
  throw std::runtime_error("command not found in trace: " + name);
}

void expectStrings(const std::vector<std::string>& actual, const std::vector<std::string>& expected, const std::string& what)
{
  if (actual != expected) {
    std::string message = what + ": got {";
    for (const auto& value : actual)
      message += value + ",";
    message += "} expected {";
    for (const auto& value : expected)
      message += value + ",";
    message += "}";
    throw std::runtime_error(message);
  }
}

void expectProven(const SdcTraceRecord& record, const std::vector<std::string>& expressions, const std::vector<std::string>& objects, long count)
{
  expectStrings(record.selector_exprs, expressions, "selector expressions @ " + record.raw);
  expectStrings(record.resolved_objects, objects, "resolved objects");
  require(record.resolution_attribution == trace_attribution::kProven, "selector binding was not proven: " + record.raw);
  require(record.resolved_count == count, "unexpected resolved_count for " + record.raw);
  require(record.resolved_count == static_cast<long>(record.resolved_objects.size()),
          "resolved_count must equal the number of resolved objects for " + record.raw);
  require(record.selector_resolutions.size() == expressions.size(), "one resolution row is required per selector expression");
  for (const SdcSelectorResolution& resolution : record.selector_resolutions)
    require(resolution.attribution == trace_attribution::kProven, "selector row was not proven");
}

void testDirectAndLiteralExpressions()
{
  const SdcTrace trace = SdcCommand::getInst().evalString(
                             "set_load 0.4 [get_ports out]\n"
                             "set_load 0.8 [all_inputs]\n"
                             "set_load [expr {0.2}] [get_ports out]\n"
                             "set literal {set_load 0.1 [get_ports in]}\n"
                             "set escaped \"\\[get_ports out\\]\"\n")
                                 == TCL_OK
                             ? SdcCommand::getInst().getTrace()
                             : SdcTrace{};
  require(!trace.records.empty(), "fixture must evaluate: "
                                      + std::string(Tcl_GetVar(SdcCommand::getInst().getInterp(), "errorInfo", TCL_GLOBAL_ONLY)
                                                        ? Tcl_GetVar(SdcCommand::getInst().getInterp(), "errorInfo", TCL_GLOBAL_ONLY)
                                                        : "unknown"));
  expectProven(command(trace, "set_load", 0), {"[get_ports out]"}, {"out"}, 1);
  expectProven(command(trace, "set_load", 1), {"[all_inputs]"}, {"clk", "in", "reset"}, 3);
  const SdcTraceRecord& expr = command(trace, "set_load", 2);
  expectProven(expr, {"[get_ports out]"}, {"out"}, 1);
  require(command(trace, "set", 0).resolution_attribution == trace_attribution::kNotApplicable, "brace-quoted selector text is literal");
  require(command(trace, "set", 1).resolution_attribution == trace_attribution::kNotApplicable, "escaped brackets are literal");
}

void testDirectSelectorAndDynamicCommand()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("get_ports out\nall_inputs\nget_ports missing\n") == TCL_OK, "direct selector fixture must evaluate");
  const SdcTrace trace = interpreter.getTrace();
  expectProven(command(trace, "get_ports", 0), {"get_ports out"}, {"out"}, 1);
  expectProven(command(trace, "all_inputs"), {"all_inputs"}, {"clk", "in", "reset"}, 3);
  expectProven(command(trace, "get_ports", 1), {"get_ports missing"}, {}, 0);

  require(interpreter.evalString("set cmd get_ports\nset_load 0.4 [$cmd out]\n") == TCL_OK, "dynamic command fixture must evaluate");
  const SdcTrace dynamic = interpreter.getTrace();
  const SdcTraceRecord& record = command(dynamic, "set_load");
  expectStrings(record.selector_exprs, {}, "dynamic command cannot be statically identified as a selector");
  require(record.resolution_attribution == trace_attribution::kUnattributed, "dynamic command must remain UNATTRIBUTED");
  expectStrings(record.resolved_objects, {}, "dynamic command must publish no objects");
}

void testScalarSelectorResultIsNotSplit()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("get_name {cell with space}\n") == TCL_OK, "scalar selector fixture must evaluate");
  const SdcTrace trace = interpreter.getTrace();
  const SdcTraceRecord& record = command(trace, "get_name");
  expectProven(record, {"get_name {cell with space}"}, {"cell with space"}, 1);
}

void testMultipleAndNestedSelectors()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  const int code = interpreter.evalString(
      "create_clock -name master_clk -period 10 [get_ports clk]\n"
      "set_input_delay 0.5 -clock [get_clocks master_clk] [get_ports in]\n"
      "set_load 0.4 [remove_from_collection [all_inputs] [get_ports clk]]\n");
  if (code != TCL_OK) {
    std::string details = "code=" + std::to_string(code) + " result=" + Tcl_GetStringResult(interpreter.getInterp()) + " errors=";
    for (const auto& error : interpreter.getErrors())
      details += std::to_string(error.line_number) + ":" + error.message + ";";
    require(false, "multiple-selector fixture must evaluate: " + details);
  }
  const SdcTrace trace = interpreter.getTrace();
  expectProven(command(trace, "set_input_delay"), {"[get_clocks master_clk]", "[get_ports in]"}, {"master_clk", "in"}, 2);
  expectProven(command(trace, "set_load"), {"[all_inputs]", "[get_ports clk]", "[remove_from_collection [all_inputs] [get_ports clk]]"},
               {"clk", "in", "reset", "clk", "in", "reset"}, 6);
  const auto& rows = command(trace, "set_load").selector_resolutions;
  expectStrings(rows[0].resolved_objects, {"clk", "in", "reset"}, "all_inputs row");
  expectStrings(rows[1].resolved_objects, {"clk"}, "get_ports row");
  expectStrings(rows[2].resolved_objects, {"in", "reset"}, "remove_from_collection row");
}

void testEmptySelectorIsProvenButRejected()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  const int code = interpreter.evalString("set_input_delay 0.5 -clock [get_clocks master_clk] [get_ports missing]\n");
  require(code == TCL_ERROR, "empty selector must reject");
  const SdcTrace trace = interpreter.getTrace();
  const SdcTraceRecord& record = command(trace, "set_input_delay");
  expectProven(record, {"[get_clocks master_clk]", "[get_ports missing]"}, {}, 0);
  require(record.execution_status == trace_status::kRejected && record.reason == trace_reason::kEmptyMatch,
          "empty selector must keep its execution/reason axes");
}

void testComplexWordsAreNotGuessed()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("set_load 0.4 \"[get_ports out]\"\nset text pre[get_ports in]\nset expanded {*}[get_ports out]\n") == TCL_OK,
          "complex-word fixture must evaluate");
  const SdcTrace trace = interpreter.getTrace();
  expectProven(command(trace, "set_load"), {"[get_ports out]"}, {"out"}, 1);
  const SdcTraceRecord& concatenated = command(trace, "set", 0);
  expectStrings(concatenated.selector_exprs, {"[get_ports in]"}, "concatenated selector is still syntactic evidence");
  require(concatenated.resolution_attribution == trace_attribution::kUnattributed, "concatenated substitution must not be attributed");
  expectStrings(concatenated.resolved_objects, {}, "unattributed command must publish no objects");
  const SdcTraceRecord& expanded = command(trace, "set", 1);
  expectStrings(expanded.selector_exprs, {"[get_ports out]"}, "expanded selector is syntactic evidence");
  require(expanded.resolution_attribution == trace_attribution::kUnattributed, "expanded substitution must not be attributed");
}

void testControlFlowAndEarlyReturn()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("set selected [get_ports out]\nset_load 0.4 $selected\n"
                                 "if {1} { set_load 0.3 [get_ports reset] }\n"
                                 "set_load 0.8 [get_ports in]\n")
              == TCL_OK,
          "control-flow fixture must evaluate");
  const SdcTrace trace = interpreter.getTrace();
  expectProven(command(trace, "set"), {"[get_ports out]"}, {"out"}, 1);
  require(command(trace, "set_load", 0).selector_exprs.empty(), "the variable reference itself contains no selector expression");
  require(command(trace, "set_load", 0).resolution_attribution == trace_attribution::kNotApplicable, "a variable reference is NOT_APPLICABLE");
  expectProven(command(trace, "set_load", 1), {"[get_ports in]"}, {"in"}, 1);
  require(command(trace, "if").resolution_attribution == trace_attribution::kNotApplicable, "brace-quoted body is not a direct substitution");

  require(interpreter.evalString("set_load 0.4 [get_ports out]\nreturn\nset_load 0.8 [get_ports in]\n") == TCL_OK, "return fixture must evaluate");
  const SdcTrace returned = interpreter.getTrace();
  expectProven(command(returned, "set_load", 0), {"[get_ports out]"}, {"out"}, 1);
  const SdcTraceRecord& unreachable = command(returned, "set_load", 1);
  expectStrings(unreachable.selector_exprs, {"[get_ports in]"}, "unreachable selector expression");
  require(unreachable.execution_status == trace_status::kUnknown, "return makes reachability unknown");
  require(unreachable.resolution_attribution == trace_attribution::kUnattributed && unreachable.resolved_objects.empty(),
          "unreachable selector must not claim objects");
}

void testSameLineAndNestedSource()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("set_load 0.4 [get_ports out]; set_load 0.8 [get_ports in]\n") == TCL_OK, "same-line fixture must evaluate");
  const SdcTrace same_line = interpreter.getTrace();
  expectProven(command(same_line, "set_load", 0), {"[get_ports out]"}, {"out"}, 1);
  expectProven(command(same_line, "set_load", 1), {"[get_ports in]"}, {"in"}, 1);

  {
    std::ofstream nested("sdc_selector_nested.sdc");
    nested << "set_load 0.3 [get_ports reset]\n";
  }
  std::ofstream outer("sdc_selector_outer.sdc");
  outer << "set_load 0.4 [get_ports out]\nsource sdc_selector_nested.sdc\nset_load 0.8 [get_ports in]\n";
  outer.close();
  require(interpreter.evalScriptFile("sdc_selector_outer.sdc") == TCL_OK, "nested-source fixture must evaluate");
  const SdcTrace nested = interpreter.getTrace();
  expectProven(command(nested, "set_load", 0), {"[get_ports out]"}, {"out"}, 1);
  expectProven(command(nested, "set_load", 1), {"[get_ports reset]"}, {"reset"}, 1);
  expectProven(command(nested, "set_load", 2), {"[get_ports in]"}, {"in"}, 1);
}

void testParsedOptionsAndJson()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("set_input_delay 0.50 -max -clock master_clk [get_ports in]\n") == TCL_OK, "options fixture must evaluate");
  const SdcTraceRecord& record = command(interpreter.getTrace(), "set_input_delay");
  require(record.options_parsed.size() == 4, "delay, -max, -clock and positional objects must all be parsed");
  require(record.options_parsed[0].name == "delay" && record.options_parsed[0].value == "0.5", "double option must be canonical");
  require(record.options_parsed[1].name == "-max" && record.options_parsed[1].is_switch, "switch must be explicit");
  require(record.options_parsed[2].name == "-clock" && record.options_parsed[2].value == "master_clk", "named option must be explicit");
  require(record.options_parsed[3].name == "objects" && record.options_parsed[3].value == "in", "positional argument must be explicit");
  const nlohmann::json json = traceToJson(interpreter.getTrace());
  const auto& row = json.at("records").at(0);
  require(row.at("options_parsed").size() == 4, "JSON must carry parsed options");
  expectStrings(row.at("selector_exprs").get<std::vector<std::string>>(), {"[get_ports in]"}, "JSON selector expressions");
  expectStrings(row.at("resolved_objects").get<std::vector<std::string>>(), {"in"}, "JSON resolved objects");
  require(row.at("resolution_attribution") == trace_attribution::kProven, "JSON must carry attribution");
}

}  // namespace

int main()
{
  Logger::initInst();
  DataManager::initInst();
  SdcCommand::initInst();
  sdc::registerSdcCommands(SdcCommand::getInst());
  SdcCommand::setTraceEnabled(true);
  int status = 0;
  try {
    buildDesign();
    testDirectAndLiteralExpressions();
    testDirectSelectorAndDynamicCommand();
    testScalarSelectorResultIsNotSplit();
    testMultipleAndNestedSelectors();
    testEmptySelectorIsProvenButRejected();
    testComplexWordsAreNotGuessed();
    testControlFlowAndEarlyReturn();
    testSameLineAndNestedSource();
    testParsedOptionsAndJson();
    STALOG.info(Loc::current(), "SDC selector trace tests passed");
  } catch (const std::exception& error) {
    STALOG.warn(Loc::current(), error.what());
    status = 1;
  }
  SdcCommand::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
  return status;
}
