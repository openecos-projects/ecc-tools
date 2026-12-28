// SPDX-License-Identifier: MulanPSL-2.0
//
// Structured dump of the retained SDC model (plan P1, channel into the Python
// fidelity comparator).
//
// write_sdc emits effective SDC text, which the Python side must not parse (no
// Tcl parser, plan §5). This dump serialises the same retained model to JSON so
// the comparator can compare the hand-written golden oracle [A] against what
// iSTA actually kept, without re-implementing Tcl. It is a faithful projection
// of the model: no normalisation, no policy, no defaulting beyond what the
// accessors already expose.

#pragma once

#include "json.hpp"

#include "Database.hpp"
#include "sdc/Sdc.hpp"
#include "common/AnalysisType.hpp"
#include "common/TransType.hpp"
#include "common/TimingCaseValue.hpp"

namespace ista {

namespace sdc_dump {

inline const char* exceptionTypeName(TimingExceptionType type)
{
  switch (type) {
    case TimingExceptionType::kFalsePath:
      return "false_path";
    case TimingExceptionType::kMaxDelay:
      return "max_delay";
    case TimingExceptionType::kMinDelay:
      return "min_delay";
    case TimingExceptionType::kMulticycle:
      return "multicycle";
  }
  return "unknown";
}

inline const char* clockGroupTypeName(TimingClockGroupType type)
{
  switch (type) {
    case TimingClockGroupType::kAsynchronous:
      return "asynchronous";
    case TimingClockGroupType::kLogicallyExclusive:
      return "logically_exclusive";
    case TimingClockGroupType::kPhysicallyExclusive:
      return "physically_exclusive";
    case TimingClockGroupType::kExclusive:
      return "exclusive";
  }
  return "unknown";
}

inline const char* caseValueName(TimingCaseValue value)
{
  switch (value) {
    case TimingCaseValue::kNone:
      return "none";
    case TimingCaseValue::kZero:
      return "zero";
    case TimingCaseValue::kOne:
      return "one";
    case TimingCaseValue::kStatic:
      return "static";
    case TimingCaseValue::kRise:
      return "rise";
    case TimingCaseValue::kFall:
      return "fall";
  }
  return "unknown";
}

inline const char* exceptionObjectTypeName(ExceptionObjectType type)
{
  switch (type) {
    case ExceptionObjectType::kPort:
      return "port";
    case ExceptionObjectType::kPin:
      return "pin";
    case ExceptionObjectType::kCell:
      return "cell";
    case ExceptionObjectType::kNet:
      return "net";
    case ExceptionObjectType::kClock:
      return "clock";
  }
  return "unknown";
}

inline const char* electricalRuleName(ElectricalRule rule)
{
  return rule == ElectricalRule::kTransition ? "transition" : "capacitance";
}

inline const char* limitObjectName(LimitObject object)
{
  switch (object) {
    case LimitObject::kDesign:
      return "design";
    case LimitObject::kPort:
      return "port";
    case LimitObject::kPin:
      return "pin";
    case LimitObject::kLibPin:
      return "lib_pin";
    case LimitObject::kClock:
      return "clock";
  }
  return "unknown";
}

inline const char* derateDelayName(DerateDelay kind)
{
  switch (kind) {
    case DerateDelay::kCell:
      return "cell";
    case DerateDelay::kNet:
      return "net";
    case DerateDelay::kCheck:
      return "check";
    case DerateDelay::kPeriod:
      return "period";
    case DerateDelay::kWidth:
      return "width";
  }
  return "unknown";
}

inline const char* derateObjectName(DerateObject object)
{
  switch (object) {
    case DerateObject::kDesign:
      return "design";
    case DerateObject::kHierarchy:
      return "hierarchy";
    case DerateObject::kLibCell:
      return "lib_cell";
    case DerateObject::kCell:
      return "cell";
    case DerateObject::kNet:
      return "net";
  }
  return "unknown";
}

inline nlohmann::json exceptionObjects(const ExceptionObjects& objects)
{
  nlohmann::json result = nlohmann::json::array();
  for (const ExceptionObject& object : objects)
    result.push_back({{"type", exceptionObjectTypeName(object.type)}, {"name", object.name}});
  return result;
}

inline const char* variationName(ClockVariation variation)
{
  return variation == ClockVariation::kEarly ? "early" : "late";
}

// Latencies are stored as nested maps keyed by analysis/variation/transition.
// Flattening them by their own keys keeps the projection faithful: an unset cell
// simply is not present, and nothing is filled in with a default.
inline nlohmann::json sourceLatency(const ClockSourceLatency& latency)
{
  nlohmann::json result = nlohmann::json::object();
  for (const auto& [analysis, variations] : latency) {
    nlohmann::json by_variation = nlohmann::json::object();
    for (const auto& [variation, transitions] : variations) {
      nlohmann::json by_transition = nlohmann::json::object();
      for (const auto& [transition, value] : transitions)
        by_transition[GetTransTypeName{}(transition)] = value;
      by_variation[variationName(variation)] = std::move(by_transition);
    }
    result[GetAnalysisTypeName{}(analysis)] = std::move(by_variation);
  }
  return result;
}

inline nlohmann::json networkLatency(const std::map<AnalysisType, std::map<TransType, double>>& latency)
{
  nlohmann::json result = nlohmann::json::object();
  for (const auto& [analysis, transitions] : latency) {
    nlohmann::json by_transition = nlohmann::json::object();
    for (const auto& [transition, value] : transitions)
      by_transition[GetTransTypeName{}(transition)] = value;
    result[GetAnalysisTypeName{}(analysis)] = std::move(by_transition);
  }
  return result;
}

inline nlohmann::json optionalValue(const std::optional<double>& value)
{
  return value.has_value() ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

inline nlohmann::json ioDelays(const std::vector<TimingIoDelay>& delays)
{
  nlohmann::json result = nlohmann::json::array();
  for (const TimingIoDelay& delay : delays) {
    result.push_back({{"clock", delay.get_clock_name()},
                      {"delay", delay.get_delay()},
                      {"analysis", GetAnalysisTypeName{}(delay.get_analysis_type())},
                      {"trans", GetTransTypeName{}(delay.get_trans_type())},
                      {"clock_trans", GetTransTypeName{}(delay.get_clock_trans_type())},
                      {"reference_pin", delay.get_reference_pin()},
                      {"level_sensitive", delay.get_level_sensitive()},
                      {"network_latency_included", delay.get_network_latency_included()},
                      {"source_latency_included", delay.get_source_latency_included()}});
  }
  return result;
}

}  // namespace sdc_dump

// Project the retained model onto JSON. `database` supplies both the Sdc model
// and the Liberty unit scales so values are emitted in their stored form.
inline nlohmann::json dumpSdcModel(const Database& database)
{
  const Sdc& sdc = database.sdc();
  nlohmann::json root;

  // Clocks.
  nlohmann::json clocks = nlohmann::json::object();
  for (const auto& [name, clock] : sdc.get_clock_map()) {
    nlohmann::json entry;
    entry["period"] = clock.get_period();
    entry["waveform"] = clock.get_waveform();
    entry["is_generated"] = clock.get_is_generated();
    entry["master_clock"] = clock.get_master_clock_name();
    entry["comment"] = clock.get_comment();
    // set_clock_uncertainty in its single-clock form stores on the clock itself
    // (ClockUncertainty.cpp:158-163), not in the inter-clock list, so both forms
    // must be projected for the model to show a clock's uncertainty at all.
    entry["setup_uncertainty"] = clock.get_setup_uncertainty();
    entry["hold_uncertainty"] = clock.get_hold_uncertainty();
    if (clock.get_is_generated()) {
      nlohmann::json generated;
      const auto& definition = clock.get_generated_clock_definition();
      generated["source"] = definition ? definition->master_source : clock.get_master_source();
      generated["divide_by"] = definition && definition->divide_by ? nlohmann::json(*definition->divide_by) : nlohmann::json(nullptr);
      generated["multiply_by"] = definition && definition->multiply_by ? nlohmann::json(*definition->multiply_by) : nlohmann::json(nullptr);
      generated["targets"] = definition ? definition->targets : std::vector<std::string>{};
      generated["invert"] = definition && definition->invert;
      entry["generated"] = std::move(generated);
    }
    clocks[name] = std::move(entry);
  }
  root["clocks"] = std::move(clocks);

  // Per-object clock annotations (propagated, latencies, uncertainty). These are
  // stored per pin/clock rather than in a list, so a dump that only walks lists
  // would report them as lost.
  nlohmann::json pin_constraints = nlohmann::json::object();
  for (const auto& [object, by_clock] : sdc.clockPinConstraints()) {
    nlohmann::json entry = nlohmann::json::object();
    for (const auto& [clock, constraint] : by_clock) {
      nlohmann::json item;
      item["propagated"] = constraint.propagated.has_value() ? nlohmann::json(*constraint.propagated) : nlohmann::json(nullptr);
      item["setup_uncertainty"] = sdc_dump::optionalValue(constraint.setup_uncertainty);
      item["hold_uncertainty"] = sdc_dump::optionalValue(constraint.hold_uncertainty);
      item["source_latency"] = sdc_dump::sourceLatency(constraint.source_latency);
      item["network_latency"] = sdc_dump::networkLatency(constraint.network_latency);
      entry[clock] = std::move(item);
    }
    pin_constraints[object] = std::move(entry);
  }
  root["clock_pin_constraints"] = std::move(pin_constraints);

  // Clock groups.
  nlohmann::json groups = nlohmann::json::array();
  for (const TimingClockGroup& group : sdc.get_clock_group_list()) {
    nlohmann::json entry;
    entry["name"] = group.get_name();
    entry["type"] = sdc_dump::clockGroupTypeName(group.get_type());
    entry["allow_paths"] = group.get_allow_paths();
    entry["comment"] = group.get_comment();
    nlohmann::json group_list = nlohmann::json::array();
    for (const auto& clocks_in_group : group.get_groups())
      group_list.push_back(clocks_in_group);
    entry["groups"] = std::move(group_list);
    groups.push_back(std::move(entry));
  }
  root["clock_groups"] = std::move(groups);

  // Per-port constraints.
  nlohmann::json ports = nlohmann::json::object();
  for (const auto& [name, constraint] : sdc.get_port_constraint_map()) {
    nlohmann::json entry;
    entry["input_delays"] = sdc_dump::ioDelays(constraint.get_input_delay_list());
    entry["output_delays"] = sdc_dump::ioDelays(constraint.get_output_delay_list());
    nlohmann::json loads = nlohmann::json::array();
    for (const TimingPortLoad& load : constraint.get_loads())
      loads.push_back({{"analysis", GetAnalysisTypeName{}(load.analysis)},
                       {"trans", GetTransTypeName{}(load.transition)},
                       {"value", load.value},
                       {"wire", load.wire}});
    entry["loads"] = std::move(loads);
    entry["has_input_transition"] = constraint.get_has_input_transition();
    entry["input_transition_max"] = constraint.get_input_transition(AnalysisType::kMax, TransType::kRise);
    entry["input_transition_min"] = constraint.get_input_transition(AnalysisType::kMin, TransType::kRise);
    ports[name] = std::move(entry);
  }
  root["port_constraints"] = std::move(ports);

  // Path exceptions (false path, multicycle, max/min delay).
  nlohmann::json exceptions = nlohmann::json::array();
  for (const TimingException& exception : sdc.get_path_exception_list()) {
    nlohmann::json entry;
    entry["type"] = sdc_dump::exceptionTypeName(exception.get_type());
    entry["setup"] = exception.get_setup();
    entry["hold"] = exception.get_hold();
    entry["rise"] = exception.get_rise();
    entry["fall"] = exception.get_fall();
    entry["delay"] = exception.get_delay();
    entry["setup_multiplier"] = exception.get_setup_multiplier().has_value() ? nlohmann::json(*exception.get_setup_multiplier()) : nlohmann::json(nullptr);
    entry["hold_multiplier"] = exception.get_hold_multiplier().has_value() ? nlohmann::json(*exception.get_hold_multiplier()) : nlohmann::json(nullptr);
    entry["ignore_clock_latency"] = exception.get_ignore_clock_latency();
    entry["comment"] = exception.get_comment();
    entry["from"] = sdc_dump::exceptionObjects(exception.get_from_objects());
    entry["to"] = sdc_dump::exceptionObjects(exception.get_to_objects());
    nlohmann::json through = nlohmann::json::array();
    for (const TimingExceptionThrough& passage : exception.get_through_list())
      through.push_back({{"objects", sdc_dump::exceptionObjects(passage.get_objects())}, {"trans", GetTransTypeName{}(passage.get_trans_type())}});
    entry["through"] = std::move(through);
    exceptions.push_back(std::move(entry));
  }
  root["path_exceptions"] = std::move(exceptions);

  // Clock uncertainty.
  nlohmann::json uncertainty = nlohmann::json::array();
  for (const TimingClockUncertainty& item : sdc.get_clock_uncertainty_list()) {
    uncertainty.push_back({{"from_clocks", item.get_from_clocks()},
                           {"to_clocks", item.get_to_clocks()},
                           {"setup", item.get_setup()},
                           {"hold", item.get_hold()},
                           {"value", item.get_value()},
                           {"from_trans", GetTransTypeName{}(item.get_from_trans_type())},
                           {"to_trans", GetTransTypeName{}(item.get_to_trans_type())}});
  }
  root["clock_uncertainty"] = std::move(uncertainty);

  // Case analysis.
  nlohmann::json case_analysis = nlohmann::json::object();
  for (const auto& [object, value] : sdc.get_case_analysis_map())
    case_analysis[object] = sdc_dump::caseValueName(value);
  root["case_analysis"] = std::move(case_analysis);

  // Timing derates (explicit factors; the normal contract preserves these).
  nlohmann::json derates = nlohmann::json::array();
  for (const auto& [key, factor] : sdc.timingDerates().entries()) {
    const auto& [analysis, clock_path, edge, kind, object, name, increment] = key;
    derates.push_back({{"analysis", GetAnalysisTypeName{}(analysis)},
                       {"clock_path", clock_path},
                       {"edge", GetTransTypeName{}(edge)},
                       {"delay_kind", sdc_dump::derateDelayName(kind)},
                       {"object", sdc_dump::derateObjectName(object)},
                       {"name", name},
                       {"increment", increment},
                       {"factor", factor}});
  }
  root["derates"] = std::move(derates);

  // Electrical limits + fanout.
  nlohmann::json electrical;
  electrical["max_fanout"] = sdc.get_max_fanout().has_value() ? nlohmann::json(*sdc.get_max_fanout()) : nlohmann::json(nullptr);
  nlohmann::json port_fanout = nlohmann::json::object();
  for (const auto& [port, value] : sdc.get_port_max_fanout_map())
    port_fanout[port] = value;
  electrical["port_max_fanout"] = std::move(port_fanout);
  nlohmann::json limits = nlohmann::json::array();
  for (const ElectricalLimit& limit : sdc.electricalLimits().entries()) {
    limits.push_back({{"rule", sdc_dump::electricalRuleName(limit.rule)},
                      {"object", sdc_dump::limitObjectName(limit.object)},
                      {"name", limit.name},
                      {"clock_path", limit.clock_path},
                      {"edge", GetTransTypeName{}(limit.edge)},
                      {"value", limit.value},
                      {"force", limit.force}});
  }
  electrical["limits"] = std::move(limits);
  root["electrical_limits"] = std::move(electrical);

  // Units (so the consumer can interpret raw magnitudes).
  root["units"] = {{"time_in_ns", database.liberty().timeUnitInNs()}, {"cap_in_pf", database.liberty().capUnitInPf()}};

  return root;
}

}  // namespace ista
