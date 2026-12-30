// SPDX-License-Identifier: MulanPSL-2.0

#include <string>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "SdcCommand.hpp"
#include "SdcTestDesign.hpp"
#include "SdcTraceJson.hpp"

using namespace ista;

namespace {

const SdcTraceRecord& command(const SdcTrace& trace, const std::string& name)
{
  for (const SdcTraceRecord& record : trace.records)
    if (record.command == name)
      return record;
  throw std::runtime_error("command not found: " + name);
}

bool hasApplied(const SdcTraceRecord& record, const std::string& type, const std::string& name, const std::string& role)
{
  for (const SdcAppliedObject& object : record.applied_to)
    if (object.type == type && object.name == name && object.role == role)
      return true;
  return false;
}

void testDirectTargetsAndReferences()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("create_clock -name master_clk -period 10 [get_ports clk]\n"
                                 "set_input_delay 0.4 -clock [get_clocks master_clk] [get_ports in]\n"
                                 "set_load 0.3 [get_ports out]\n")
              == TCL_OK,
          "direct target fixture must evaluate");
  const SdcTrace trace = interpreter.getTrace();

  const SdcTraceRecord& clock = command(trace, "create_clock");
  require(hasApplied(clock, "clock", "master_clk", "created_clock"), "created clock must be reported");
  require(hasApplied(clock, "port", "clk", "clock_source"), "clock source must be typed as port");
  require(clock.applied_to_attribution == trace_attribution::kProven, "create_clock applied_to must be proven");

  const SdcTraceRecord& delay = command(trace, "set_input_delay");
  require(delay.applied_to.size() == 1 && hasApplied(delay, "port", "in", "target"), "only the input port is an applied target");
  require(!hasApplied(delay, "clock", "master_clk", "target"), "-clock is a reference, not an applied target");
  require(delay.applied_to_attribution == trace_attribution::kProven, "set_input_delay applied_to must be proven");
  require(delay.options_parsed[0].value == "0.4", "double options must use shortest round-trip form");

  const SdcTraceRecord& load = command(trace, "set_load");
  require(load.applied_to.size() == 1 && hasApplied(load, "port", "out", "target"), "set_load must report the output port");
}

void testPathPredicatesAndUnboundedReset()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("set_false_path -from [get_ports in] -to [get_ports out]\n"
                                 "set_false_path -from [get_ports in]\n"
                                 "set_max_delay 5\n"
                                 "set_false_path -from [get_ports missing]\n"
                                 "reset_path -from [get_ports in]\n")
              == TCL_OK,
          "path fixture must evaluate");
  const SdcTrace trace = interpreter.getTrace();

  const SdcTraceRecord& full = command(trace, "set_false_path");
  require(full.applied_to_scope == "PATH_PREDICATE", "path exceptions must declare predicate scope");
  require(hasApplied(full, "port", "in", "from") && hasApplied(full, "port", "out", "to"), "path endpoints must retain their roles");
  require(full.applied_to_wildcards.empty(), "explicit path has no wildcard sides");
  require(full.applied_to_attribution == trace_attribution::kProven, "path predicate evidence must be proven");

  std::vector<const SdcTraceRecord*> false_paths;
  for (const SdcTraceRecord& record : trace.records)
    if (record.command == "set_false_path")
      false_paths.push_back(&record);
  require(false_paths.size() == 3, "three false-path records expected");
  require(false_paths[1]->applied_to_wildcards == std::vector<std::string>{"to"}, "omitted -to must be a wildcard, not an empty list");
  require(
      false_paths[2]->applied_to.empty() && false_paths[2]->applied_to_attribution == trace_attribution::kProven && false_paths[2]->applied_to_scope == "NONE",
      "an empty selector is a proven no-op, not an unreported application");

  const SdcTraceRecord& delay = command(trace, "set_max_delay");
  require(delay.applied_to.empty() && delay.applied_to_wildcards == std::vector<std::string>({"from", "to"}),
          "selector-free path delay is design-wide through wildcard sides");
  require(delay.applied_to_attribution == trace_attribution::kProven, "wildcard path evidence must be proven");

  const SdcTraceRecord& reset = command(trace, "reset_path");
  require(reset.applied_to.empty() && reset.applied_to_attribution == trace_attribution::kUnattributed && reset.applied_to_scope == "UNBOUNDED_MUTATION",
          "reset_path must not pretend its filter is the complete applied set");
}

void testRelationsAndControlFlowIsolation()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  require(interpreter.evalString("create_clock -name ref_clk -period 20\n"
                                 "set_clock_groups -asynchronous -group [get_clocks master_clk] -group [get_clocks ref_clk]\n"
                                 "if {1} { set_load 0.2 [get_ports out] }\n")
              == TCL_OK,
          "relation fixture must evaluate");
  const SdcTrace trace = interpreter.getTrace();

  const SdcTraceRecord& groups = command(trace, "set_clock_groups");
  require(groups.applied_to_scope == "CLOCK_RELATION", "clock groups are a relation");
  require(hasApplied(groups, "clock", "master_clk", "group_member") && hasApplied(groups, "clock", "ref_clk", "group_member"),
          "both group members must be reported");
  require(groups.applied_to_attribution == trace_attribution::kProven, "group evidence must be proven");

  const SdcTraceRecord& conditional = command(trace, "if");
  require(conditional.applied_to.empty() && conditional.applied_to_attribution == trace_attribution::kNotApplicable,
          "a constraint in an if body must not be attributed to the if record");

  const nlohmann::json json = traceToJson(trace);
  const auto& group_json = json.at("records").at(1);
  require(group_json.at("applied_to").size() == 2 && group_json.at("applied_to_scope") == "CLOCK_RELATION"
              && group_json.at("applied_to_attribution") == trace_attribution::kProven,
          "JSON must carry typed applied-to evidence");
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
    testDirectTargetsAndReferences();
    testPathPredicatesAndUnboundedReset();
    testRelationsAndControlFlowIsolation();
    STALOG.info(Loc::current(), "SDC applied-to trace tests passed");
  } catch (const std::exception& error) {
    STALOG.warn(Loc::current(), error.what());
    status = 1;
  }
  SdcCommand::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
  return status;
}
