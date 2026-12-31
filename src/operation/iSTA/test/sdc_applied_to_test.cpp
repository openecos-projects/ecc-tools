// SPDX-License-Identifier: MulanPSL-2.0

#include <set>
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

// Every key and string value reachable from `value`.
void collectStrings(const nlohmann::json& value, std::set<std::string>& out)
{
  if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      out.insert(it.key());
      collectStrings(it.value(), out);
    }
  } else if (value.is_array()) {
    for (const auto& item : value)
      collectStrings(item, out);
  } else if (value.is_string()) {
    out.insert(value.get<std::string>());
  }
}

// The names involved in every place the two retained-model projections differ.
// A command's applied_to must be a subset of this: the model is the
// independent record of what the command actually changed.
std::set<std::string> changedNames(const nlohmann::json& before, const nlohmann::json& after)
{
  std::set<std::string> out;
  if (before == after)
    return out;
  if (before.is_object() && after.is_object()) {
    std::set<std::string> keys;
    for (auto it = before.begin(); it != before.end(); ++it)
      keys.insert(it.key());
    for (auto it = after.begin(); it != after.end(); ++it)
      keys.insert(it.key());
    for (const std::string& key : keys) {
      const bool had = before.contains(key);
      const bool has = after.contains(key);
      if (had && has) {
        const auto nested = changedNames(before[key], after[key]);
        out.insert(nested.begin(), nested.end());
      } else {
        out.insert(key);
        collectStrings(had ? before[key] : after[key], out);
      }
    }
    return out;
  }
  collectStrings(before, out);
  collectStrings(after, out);
  return out;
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
  require(reset.applied_to_locked, "reset_path's explicit UNATTRIBUTED must lock its record against later PROVEN evidence");
}

// An explicit UNATTRIBUTED, as reset_path reports, is final: later PROVEN
// evidence must never silently upgrade it. A default UNATTRIBUTED, which every
// constraint record starts from, stays upgradeable so ordinary commands can
// still publish proven evidence.
void testExplicitUnattributedIsNeverUpgraded()
{
  SdcTraceRecord explicit_mark;
  require(explicit_mark.applyAppliedAttribution(trace_attribution::kUnattributed, true), "an explicit UNATTRIBUTED must be recorded");
  require(explicit_mark.applied_to_attribution == trace_attribution::kUnattributed, "the explicit mark must be visible");
  require(!explicit_mark.applyAppliedAttribution(trace_attribution::kProven, true), "PROVEN evidence must be refused once UNATTRIBUTED is explicit");
  require(explicit_mark.applied_to_attribution == trace_attribution::kUnattributed, "an explicit UNATTRIBUTED must never be upgraded to PROVEN");

  SdcTraceRecord defaulted;
  defaulted.applied_to_attribution = trace_attribution::kUnattributed;  // as prepareRecord leaves it
  require(defaulted.applyAppliedAttribution(trace_attribution::kProven, true), "a default UNATTRIBUTED must still accept PROVEN evidence");
  require(defaulted.applied_to_attribution == trace_attribution::kProven, "the default path must remain upgradeable");
}

// Channel [C] cross-check: around every command that reports PROVEN applied_to,
// the retained model must actually change, and every object the command claims
// to have touched must appear among the names that changed. A command that
// reports a proven no-op must leave the model untouched.
void testRetainedModelDiffMatchesAppliedTo()
{
  SdcCommand& interpreter = SdcCommand::getInst();
  // Values and names are distinct from the other fixtures in this binary so
  // each command is the first to touch its own model entries.
  int proven_with_targets = 0;
  int proven_no_ops = 0;
  const std::vector<std::string> commands = {
      "create_clock -name diff_clk -period 10 [get_ports clk]",
      "set_input_delay 0.6 -clock [get_clocks diff_clk] [get_ports in]",
      "set_load 0.7 [get_ports out]",
      "set_false_path -from [get_ports clk] -to [get_ports out]",
      "set_false_path -from [get_ports missing]",
  };

  for (const std::string& line : commands) {
    const nlohmann::json before = dumpSdcModel(STADM.getDatabase());
    require(interpreter.evalString(line + "\n") == TCL_OK, "model-diff fixture must evaluate: " + line);
    const nlohmann::json after = dumpSdcModel(STADM.getDatabase());
    const std::set<std::string> changed = changedNames(before, after);

    const SdcTrace trace = interpreter.getTrace();
    require(trace.records.size() == 1, "one command must produce one record: " + line);
    const SdcTraceRecord& record = trace.records.front();
    if (record.applied_to_attribution != trace_attribution::kProven)
      continue;  // only commands that report PROVEN are cross-checked
    if (record.applied_to.empty()) {
      ++proven_no_ops;
      require(changed.empty(), "a proven no-op must leave the retained model untouched: " + line);
      continue;
    }
    ++proven_with_targets;
    require(!changed.empty(), "proven targets must change the retained model: " + line);
    for (const SdcAppliedObject& object : record.applied_to)
      require(changed.count(object.name) == 1, "the model diff must involve " + object.name + " for " + line);
  }
  // Guards against a silently vacuous pass: the fixture must really exercise
  // both branches of the cross-check.
  require(proven_with_targets == 4, "four commands must report proven targets, got " + std::to_string(proven_with_targets));
  require(proven_no_ops == 1, "one command must report a proven no-op, got " + std::to_string(proven_no_ops));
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
    testRetainedModelDiffMatchesAppliedTo();
    testDirectTargetsAndReferences();
    testPathPredicatesAndUnboundedReset();
    testExplicitUnattributedIsNeverUpgraded();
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
