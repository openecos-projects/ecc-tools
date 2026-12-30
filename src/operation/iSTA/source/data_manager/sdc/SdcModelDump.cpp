// SPDX-License-Identifier: MulanPSL-2.0
#include "SdcModelDump.hpp"

#include "Database.hpp"
#include "common/AnalysisType.hpp"
#include "common/TimingCaseValue.hpp"
#include "common/TimingValues.hpp"
#include "common/TransType.hpp"
#include "json.hpp"
#include "sdc/Sdc.hpp"

namespace ista {

namespace {

const char* exceptionTypeName(TimingExceptionType type)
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

const char* clockGroupTypeName(TimingClockGroupType type)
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

const char* caseValueName(TimingCaseValue value)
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

const char* exceptionObjectTypeName(ExceptionObjectType type)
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

const char* electricalRuleName(ElectricalRule rule)
{
  return rule == ElectricalRule::kTransition ? "transition" : "capacitance";
}

const char* limitObjectName(LimitObject object)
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

const char* derateDelayName(DerateDelay kind)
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

const char* derateObjectName(DerateObject object)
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

nlohmann::json exceptionObjects(const ExceptionObjects& objects)
{
  nlohmann::json result = nlohmann::json::array();
  for (const ExceptionObject& object : objects)
    result.push_back({{"type", exceptionObjectTypeName(object.type)}, {"name", object.name}});
  return result;
}

const char* variationName(ClockVariation variation)
{
  return variation == ClockVariation::kEarly ? "early" : "late";
}

// Latencies are stored as nested maps keyed by analysis/variation/transition.
// Flattening them by their own keys keeps the projection faithful: an unset cell
// simply is not present, and nothing is filled in with a default.
nlohmann::json sourceLatency(const ClockSourceLatency& latency)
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

nlohmann::json analysisEdges(const AnalysisEdgeValues& latency)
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

template <class T>
nlohmann::json optionalValue(const std::optional<T>& value)
{
  return value.has_value() ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

nlohmann::json ioDelays(const std::vector<TimingIoDelay>& delays)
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

const char* sourceKind(ClockSourceKind kind)
{
  switch (kind) {
    case ClockSourceKind::kPort:
      return "port";
    case ClockSourceKind::kPin:
      return "pin";
    case ClockSourceKind::kNet:
      return "net";
  }
  return "unknown";
}

nlohmann::json sourceKinds(const std::vector<ClockSourceKind>& kinds)
{
  auto result = nlohmann::json::array();
  for (auto kind : kinds)
    result.push_back(sourceKind(kind));
  return result;
}

nlohmann::json generatedClock(const TimingClock& clock)
{
  const auto& def = clock.get_generated_clock_definition();
  nlohmann::json result;
  result["source"] = def ? def->master_source : clock.get_master_source();
  result["divide_by"] = def ? optionalValue(def->divide_by) : nlohmann::json(nullptr);
  result["multiply_by"] = def ? optionalValue(def->multiply_by) : nlohmann::json(nullptr);
  result["targets"] = def ? def->targets : std::vector<std::string>{};
  result["invert"] = def && def->invert;
  if (def) {
    result["master_clock"] = optionalValue(def->master_clock);
    result["source_kind"] = sourceKind(def->master_source_kind);
    result["target_kinds"] = sourceKinds(def->target_kinds);
    result["duty_cycle"] = optionalValue(def->duty_cycle);
    result["edges"] = optionalValue(def->edges);
    result["edge_shifts"] = optionalValue(def->edge_shifts);
    result["preinvert"] = def->preinvert;
    result["combinational"] = def->combinational;
    result["add"] = def->add;
  }
  return result;
}

nlohmann::json dumpClocks(const Sdc& sdc)
{
  nlohmann::json clocks = nlohmann::json::object();
  for (const auto& [name, clock] : sdc.get_clock_map()) {
    nlohmann::json entry;
    entry["period"] = clock.get_period();
    entry["waveform"] = clock.get_waveform();
    entry["is_generated"] = clock.get_is_generated();
    entry["master_clock"] = clock.get_master_clock_name();
    entry["comment"] = clock.get_comment();
    entry["sources"] = clock.get_source_list();
    entry["source_objects"] = clock.get_source_objects();
    entry["source_kinds"] = sourceKinds(clock.get_source_kinds());
    entry["propagated"] = clock.get_is_propagated();
    entry["source_latency"] = sourceLatency(clock.get_source_latency_map());
    entry["network_latency"] = analysisEdges(clock.get_network_latency_map());
    entry["transition"] = analysisEdges(clock.get_transition_map());
    entry["setup_uncertainty"] = clock.get_setup_uncertainty();
    entry["hold_uncertainty"] = clock.get_hold_uncertainty();
    if (clock.get_is_generated())
      entry["generated"] = generatedClock(clock);
    clocks[name] = std::move(entry);
  }
  return clocks;
}

nlohmann::json dumpClockPinConstraints(const Sdc& sdc)
{
  nlohmann::json pin_constraints = nlohmann::json::object();
  for (const auto& [object, by_clock] : sdc.clockPinConstraints()) {
    nlohmann::json entry = nlohmann::json::object();
    for (const auto& [clock, constraint] : by_clock) {
      nlohmann::json item;
      item["propagated"] = constraint.propagated.has_value() ? nlohmann::json(*constraint.propagated) : nlohmann::json(nullptr);
      item["setup_uncertainty"] = optionalValue(constraint.setup_uncertainty);
      item["hold_uncertainty"] = optionalValue(constraint.hold_uncertainty);
      item["source_latency"] = sourceLatency(constraint.source_latency);
      item["network_latency"] = analysisEdges(constraint.network_latency);
      entry[clock] = std::move(item);
    }
    pin_constraints[object] = std::move(entry);
  }
  return pin_constraints;
}

nlohmann::json dumpClockGroups(const Sdc& sdc)
{
  nlohmann::json groups = nlohmann::json::array();
  for (const TimingClockGroup& group : sdc.get_clock_group_list()) {
    nlohmann::json entry;
    entry["name"] = group.get_name();
    entry["type"] = clockGroupTypeName(group.get_type());
    entry["allow_paths"] = group.get_allow_paths();
    entry["comment"] = group.get_comment();
    nlohmann::json group_list = nlohmann::json::array();
    for (const auto& clocks_in_group : group.get_groups())
      group_list.push_back(clocks_in_group);
    entry["groups"] = std::move(group_list);
    groups.push_back(std::move(entry));
  }
  return groups;
}

nlohmann::json dumpPortConstraints(const Sdc& sdc)
{
  nlohmann::json ports = nlohmann::json::object();
  for (const auto& [name, constraint] : sdc.get_port_constraint_map()) {
    nlohmann::json entry;
    entry["input_delays"] = ioDelays(constraint.get_input_delay_list());
    entry["output_delays"] = ioDelays(constraint.get_output_delay_list());
    nlohmann::json loads = nlohmann::json::array();
    for (const TimingPortLoad& load : constraint.get_loads())
      loads.push_back(
          {{"analysis", GetAnalysisTypeName{}(load.analysis)}, {"trans", GetTransTypeName{}(load.transition)}, {"value", load.value}, {"wire", load.wire}});
    entry["loads"] = std::move(loads);
    entry["has_input_transition"] = constraint.get_has_input_transition();
    entry["input_transition_max"] = constraint.get_input_transition(AnalysisType::kMax, TransType::kRise);
    entry["input_transition_min"] = constraint.get_input_transition(AnalysisType::kMin, TransType::kRise);
    entry["input_transitions"] = analysisEdges(constraint.inputTransitions());
    auto drivers = nlohmann::json::array();
    for (const auto& [mode, edges] : constraint.drivingCells()) {
      for (const auto& [edge, cell] : edges) {
        drivers.push_back({{"analysis", GetAnalysisTypeName{}(mode)},
                           {"trans", GetTransTypeName{}(edge)},
                           {"library", cell.get_library_name()},
                           {"cell", cell.get_cell_name()},
                           {"from_pin", cell.get_from_pin()},
                           {"to_pin", cell.get_to_pin()},
                           {"input_transition_rise", cell.get_input_transition_rise()},
                           {"input_transition_fall", cell.get_input_transition_fall()},
                           {"no_design_rule", cell.get_no_design_rule()}});
      }
    }
    entry["driving_cells"] = std::move(drivers);
    ports[name] = std::move(entry);
  }
  return ports;
}

nlohmann::json dumpPathExceptions(const Sdc& sdc)
{
  nlohmann::json exceptions = nlohmann::json::array();
  for (const TimingException& exception : sdc.get_path_exception_list()) {
    nlohmann::json entry;
    entry["type"] = exceptionTypeName(exception.get_type());
    entry["setup"] = exception.get_setup();
    entry["hold"] = exception.get_hold();
    entry["rise"] = exception.get_rise();
    entry["fall"] = exception.get_fall();
    entry["delay"] = exception.get_delay();
    entry["setup_multiplier"] = optionalValue(exception.get_setup_multiplier());
    entry["hold_multiplier"] = optionalValue(exception.get_hold_multiplier());
    entry["setup_use_end_clock"] = exception.get_setup_use_end_clock();
    entry["hold_use_end_clock"] = exception.get_hold_use_end_clock();
    entry["from_trans"] = GetTransTypeName{}(exception.get_from_trans_type());
    entry["to_trans"] = GetTransTypeName{}(exception.get_to_trans_type());
    entry["ignore_clock_latency"] = exception.get_ignore_clock_latency();
    entry["comment"] = exception.get_comment();
    entry["from"] = exceptionObjects(exception.get_from_objects());
    entry["to"] = exceptionObjects(exception.get_to_objects());
    nlohmann::json through = nlohmann::json::array();
    for (const TimingExceptionThrough& passage : exception.get_through_list())
      through.push_back({{"objects", exceptionObjects(passage.get_objects())}, {"trans", GetTransTypeName{}(passage.get_trans_type())}});
    entry["through"] = std::move(through);
    exceptions.push_back(std::move(entry));
  }
  return exceptions;
}

nlohmann::json dumpClockUncertainty(const Sdc& sdc)
{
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
  return uncertainty;
}

nlohmann::json dumpCaseAnalysis(const Sdc& sdc)
{
  nlohmann::json case_analysis = nlohmann::json::object();
  for (const auto& [object, value] : sdc.get_case_analysis_map())
    case_analysis[object] = caseValueName(value);
  return case_analysis;
}

nlohmann::json dumpDerates(const Sdc& sdc)
{
  nlohmann::json derates = nlohmann::json::array();
  for (const auto& [key, factor] : sdc.timingDerates().entries()) {
    const auto& [analysis, clock_path, edge, kind, object, name, increment] = key;
    derates.push_back({{"analysis", GetAnalysisTypeName{}(analysis)},
                       {"clock_path", clock_path},
                       {"edge", GetTransTypeName{}(edge)},
                       {"delay_kind", derateDelayName(kind)},
                       {"object", derateObjectName(object)},
                       {"name", name},
                       {"increment", increment},
                       {"factor", factor}});
  }
  return derates;
}

nlohmann::json dumpElectricalLimits(const Sdc& sdc)
{
  nlohmann::json electrical;
  electrical["max_fanout"] = sdc.get_max_fanout().has_value() ? nlohmann::json(*sdc.get_max_fanout()) : nlohmann::json(nullptr);
  nlohmann::json port_fanout = nlohmann::json::object();
  for (const auto& [port, value] : sdc.get_port_max_fanout_map())
    port_fanout[port] = value;
  electrical["port_max_fanout"] = std::move(port_fanout);
  nlohmann::json limits = nlohmann::json::array();
  for (const ElectricalLimit& limit : sdc.electricalLimits().entries()) {
    limits.push_back({{"rule", electricalRuleName(limit.rule)},
                      {"object", limitObjectName(limit.object)},
                      {"name", limit.name},
                      {"clock_path", limit.clock_path},
                      {"edge", GetTransTypeName{}(limit.edge)},
                      {"value", limit.value},
                      {"force", limit.force}});
  }
  electrical["limits"] = std::move(limits);
  return electrical;
}

}  // namespace

nlohmann::json dumpSdcModel(const Database& database)
{
  const auto& sdc = database.sdc();
  nlohmann::json root;
  root["clocks"] = dumpClocks(sdc);
  root["clock_pin_constraints"] = dumpClockPinConstraints(sdc);
  root["clock_groups"] = dumpClockGroups(sdc);
  root["port_constraints"] = dumpPortConstraints(sdc);
  root["path_exceptions"] = dumpPathExceptions(sdc);
  root["clock_uncertainty"] = dumpClockUncertainty(sdc);
  root["case_analysis"] = dumpCaseAnalysis(sdc);
  root["derates"] = dumpDerates(sdc);
  root["electrical_limits"] = dumpElectricalLimits(sdc);

  // Units (so the consumer can interpret raw magnitudes).
  root["units"] = {{"time_in_ns", database.liberty().timeUnitInNs()}, {"cap_in_pf", database.liberty().capUnitInPf()}};

  return root;
}

}  // namespace ista
