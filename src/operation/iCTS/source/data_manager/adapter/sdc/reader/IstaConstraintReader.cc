// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file IstaConstraintReader.cc
 * @brief Import native STA facts without retaining an engine or parser in CTS.
 */
#include "IstaConstraintReader.hh"

#include <any>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "Database.hpp"
#include "ElectricalLimits.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "STAInterface.hpp"
#include "TimingConstraints.hh"
#include "common/AnalysisType.hpp"
#include "common/TimingCaseValue.hpp"
#include "common/TransType.hpp"
#include "data_manager/DataManager.hpp"
#include "dm_config.h"
#include "idm.h"
#include "network/Network.hpp"
#include "network/Pin.hpp"
#include "sdc/ElectricalLimits.hpp"
#include "sdc/Sdc.hpp"
#include "sdc/TimingClock.hpp"

namespace icts {
namespace {

auto objectKind(ista::ClockSourceKind kind) -> SdcObjectKind
{
  switch (kind) {
    case ista::ClockSourceKind::kPin:
      return SdcObjectKind::kPin;
    case ista::ClockSourceKind::kNet:
      return SdcObjectKind::kNet;
    case ista::ClockSourceKind::kPort:
      return SdcObjectKind::kPort;
  }
  return SdcObjectKind::kUnknown;
}

auto exceptionObjectKind(ista::ExceptionObjectType kind) -> SdcObjectKind
{
  switch (kind) {
    case ista::ExceptionObjectType::kPort:
      return SdcObjectKind::kPort;
    case ista::ExceptionObjectType::kPin:
      return SdcObjectKind::kPin;
    case ista::ExceptionObjectType::kNet:
      return SdcObjectKind::kNet;
    case ista::ExceptionObjectType::kClock:
      return SdcObjectKind::kClock;
    case ista::ExceptionObjectType::kCell:
      return SdcObjectKind::kCell;
  }
  return SdcObjectKind::kUnknown;
}

auto exceptionType(ista::TimingExceptionType type) -> SdcExceptionType
{
  switch (type) {
    case ista::TimingExceptionType::kFalsePath:
      return SdcExceptionType::kFalsePath;
    case ista::TimingExceptionType::kMaxDelay:
      return SdcExceptionType::kMaxDelay;
    case ista::TimingExceptionType::kMinDelay:
      return SdcExceptionType::kMinDelay;
    case ista::TimingExceptionType::kMulticycle:
      return SdcExceptionType::kMulticycle;
  }
  return SdcExceptionType::kFalsePath;
}

auto objectName(const ista::Database& database, SdcObjectKind kind, const std::string& name) -> std::string;

auto exceptionObjects(const ista::Database& database, const ista::ExceptionObjects& objects) -> std::vector<SdcObjectRef>
{
  std::vector<SdcObjectRef> result;
  result.reserve(objects.size());
  for (const auto& object : objects) {
    const auto kind = exceptionObjectKind(object.type);
    result.push_back({.kind = kind, .name = objectName(database, kind, object.name)});
  }
  return result;
}

auto electricalScope(ista::LimitObject scope) -> SdcElectricalScope
{
  switch (scope) {
    case ista::LimitObject::kDesign:
      return SdcElectricalScope::kDesign;
    case ista::LimitObject::kPort:
      return SdcElectricalScope::kPort;
    case ista::LimitObject::kPin:
      return SdcElectricalScope::kPin;
    case ista::LimitObject::kLibPin:
      return SdcElectricalScope::kLibPin;
    case ista::LimitObject::kClock:
      return SdcElectricalScope::kClock;
  }
  return SdcElectricalScope::kDesign;
}

auto transitionKind(ista::TransType edge) -> SdcTransition
{
  switch (edge) {
    case ista::TransType::kRise:
      return SdcTransition::kRise;
    case ista::TransType::kFall:
      return SdcTransition::kFall;
    case ista::TransType::kNone:
      return SdcTransition::kBoth;
  }
  return SdcTransition::kBoth;
}

auto caseValue(ista::TimingCaseValue value) -> SdcCaseValue
{
  switch (value) {
    case ista::TimingCaseValue::kZero:
      return SdcCaseValue::kZero;
    case ista::TimingCaseValue::kOne:
      return SdcCaseValue::kOne;
    case ista::TimingCaseValue::kRise:
      return SdcCaseValue::kRise;
    case ista::TimingCaseValue::kFall:
      return SdcCaseValue::kFall;
    case ista::TimingCaseValue::kStatic:
      return SdcCaseValue::kStatic;
    case ista::TimingCaseValue::kNone:
      return SdcCaseValue::kNone;
  }
  return SdcCaseValue::kNone;
}

auto objectName(const ista::Database& database, SdcObjectKind kind, const std::string& name) -> std::string
{
  if (kind != SdcObjectKind::kPin && kind != SdcObjectKind::kPort) {
    return name;
  }
  const auto pin = database.network().pins().find(name);
  if (pin == database.network().pins().end()) {
    return name;
  }
  const auto& pin_value = pin->second;
  return pin_value.get_is_port() ? pin_value.get_pin_name() : pin_value.get_instance_name() + "/" + pin_value.get_pin_name();
}

auto pinReference(const ista::Database& database, const std::string& name) -> SdcObjectRef
{
  const auto pin = database.network().pins().find(name);
  const auto kind = pin != database.network().pins().end() && pin->second.get_is_port() ? SdcObjectKind::kPort : SdcObjectKind::kPin;
  return {.kind = kind, .name = objectName(database, kind, name)};
}

auto addPinOrNet(const ista::Database& database, SdcObjectKind kind, const std::string& raw_name, std::set<std::string>& nets) -> void
{
  if (raw_name.empty()) {
    return;
  }
  const auto& network = database.network();
  if (kind == SdcObjectKind::kNet || (kind == SdcObjectKind::kUnknown && !network.pins().contains(raw_name) && !network.isHierarchyPin(raw_name))) {
    if (network.hasNet(raw_name)) {
      nets.insert(network.physicalNet(raw_name));
    }
    return;
  }
  if (kind == SdcObjectKind::kPin || kind == SdcObjectKind::kPort || kind == SdcObjectKind::kUnknown) {
    const auto pin = network.pins().find(raw_name);
    if (pin != network.pins().end()) {
      if (!pin->second.get_net_name().empty() && network.hasNet(pin->second.get_net_name())) {
        nets.insert(network.physicalNet(pin->second.get_net_name()));
      }
      return;
    }
    if (network.isHierarchyPin(raw_name)) {
      for (const auto& net : network.pinNets(raw_name)) {
        if (!net.empty() && network.hasNet(net)) {
          nets.insert(network.physicalNet(net));
        }
      }
    }
  }
}

auto clockDeclaration(const ista::Database& database, const std::string& name, const ista::TimingClock& clock) -> SdcClockDecl
{
  SdcClockDecl decl;
  decl.clock_name = name;
  decl.setup_uncertainty_ns = clock.get_setup_uncertainty();
  decl.hold_uncertainty_ns = clock.get_hold_uncertainty();
  for (const auto analysis : {ista::AnalysisType::kMin, ista::AnalysisType::kMax}) {
    const auto analysis_index = analysis == ista::AnalysisType::kMin ? 0U : 1U;
    const auto variation = analysis == ista::AnalysisType::kMin ? ista::ClockVariation::kEarly : ista::ClockVariation::kLate;
    for (const auto transition : {ista::TransType::kRise, ista::TransType::kFall}) {
      const auto transition_index = transition == ista::TransType::kRise ? 0U : 1U;
      decl.source_latency_ns.at(analysis_index).at(transition_index) = clock.get_source_latency(analysis, variation, transition);
    }
  }
  decl.period_ns = clock.get_period();
  decl.period_resolved = decl.period_ns > 0.0;
  decl.is_virtual = clock.get_source_objects().empty();
  const auto& generated = clock.get_generated_clock_definition();
  decl.kind = generated.has_value() ? SdcClockDecl::Kind::kGenerated : SdcClockDecl::Kind::kPrimary;
  decl.master_clock_name = clock.get_master_clock_name();
  if (generated.has_value()) {
    decl.divide_by = generated->divide_by.value_or(1.0);
    decl.multiply_by = generated->multiply_by.value_or(1.0);
    decl.divide_by_explicit = generated->divide_by.has_value();
    decl.multiply_by_explicit = generated->multiply_by.has_value();
    decl.invert = generated->invert;
    decl.preinvert = generated->preinvert;
    decl.combinational = generated->combinational;
    decl.add = generated->add;
    decl.duty_cycle_percent = generated->duty_cycle;
    decl.generated_edges = generated->edges.value_or(std::vector<double>{});
    decl.generated_edge_shifts_ns = generated->edge_shifts.value_or(std::vector<double>{});
    if (!generated->master_source.empty()) {
      decl.generated_sources.push_back({.kind = objectKind(generated->master_source_kind),
                                        .name = objectName(database, objectKind(generated->master_source_kind), generated->master_source)});
    }
  }
  decl.waveform_ns = clock.get_waveform();
  decl.waveform_resolved = decl.period_resolved && !decl.waveform_ns.empty();
  const auto& kinds = generated.has_value() ? generated->target_kinds : clock.get_source_kinds();
  const auto& objects = clock.get_source_objects();
  for (std::size_t index = 0U; index < objects.size(); ++index) {
    const auto kind = index < kinds.size() ? objectKind(kinds[index]) : SdcObjectKind::kUnknown;
    decl.targets.push_back({.kind = kind, .name = objectName(database, kind, objects[index])});
  }
  return decl;
}

auto rejected(SdcConstraintStatusCode status, const std::string& detail) -> SdcClockData
{
  SdcClockData data;
  data.status = status;
  data.issues.push_back({status, "native_sta_import", detail});
  data.diagnostics.push_back("native_sta_import:" + detail);
  return data;
}

struct OwnedStaSession
{
  ista::STAInterface* sta = nullptr;
  ~OwnedStaSession() { sta->destroySTA(); }
};

}  // namespace

auto IstaConstraintReader::read(const std::string& work_dir, std::shared_ptr<const idm::RawLibertyGeneration> liberty) -> SdcClockData
{
  // Check ownership before even initializing the shared STA logger/database.
  auto& sta = ista::STAInterface::getInst();
  if (ista::DataManager::isInitialized() || sta.isInitialized()) {
    return rejected(SdcConstraintStatusCode::kFileError, "ista_session_in_use");
  }
  const auto& path = dmInst->get_config().get_sdc_path();
  std::error_code error;
  if (path.empty() || !std::filesystem::is_regular_file(path, error)) {
    return rejected(SdcConstraintStatusCode::kFileError, "missing_sdc_file:" + path);
  }
  if (dmInst->get_idb_design() == nullptr || dmInst->get_idb_layout() == nullptr) {
    return rejected(SdcConstraintStatusCode::kFileError, "loaded_idb_design_required");
  }
  const auto generation = liberty ? std::move(liberty) : dmInst->get_liberty_generation();
  if (generation == nullptr || generation->get_libraries().empty()) {
    return rejected(SdcConstraintStatusCode::kFileError, "loaded_liberty_generation_required");
  }
  if (generation->get_paths() != dmInst->get_config().get_lib_paths()) {
    return rejected(SdcConstraintStatusCode::kFileError, "stale_liberty_generation");
  }
  const OwnedStaSession owned{&sta};
  std::string diagnostic;
  const std::map<std::string, std::any> config = {
      {"-temp_directory_path", (std::filesystem::path(work_dir) / "native_sta_constraints").string()},
      {"-thread_number", dmInst->get_config().get_thread_number()},
      {"-output_timing_reports", int32_t{0}},
      {"-output_timing_features", int32_t{0}},
  };
  Monitor monitor;
  const bool loaded = sta.tryInitConstraints(config, diagnostic, true, generation);
  if (ista::DataManager::isInitialized()) {
    const auto& native = ista::DataManager::getInst();
    const auto& command = native.firstSdcNetworkPromotionCommand();
    CTSLOG.info(Loc::current(), "SDC port-view promoted to full network: ", command.empty() ? 0 : 1, ", first_command=", command.empty() ? "<none>" : command,
                ", ensure_calls=", native.sdcNetworkRequests(), ", wall_s=", monitor.getElapsedSeconds());
  }
  if (!loaded) {
    return rejected(SdcConstraintStatusCode::kUnsupported, diagnostic);
  }
  return snapshot(ista::DataManager::getInst().getDatabase());
}

namespace {

auto appendTransitionValues(const std::string& name, ista::AnalysisType analysis, const auto& transitions, SdcClockData& data) -> void
{
  for (const auto& [transition, value] : transitions) {
    data.clock_transitions.push_back({.clocks = {{.kind = SdcObjectKind::kClock, .name = name}},
                                      .value_ns = value,
                                      .transition = transitionKind(transition),
                                      .min = analysis == ista::AnalysisType::kMin,
                                      .max = analysis == ista::AnalysisType::kMax});
  }
}

auto appendClockTransitions(const std::string& name, auto& clock, SdcClockData& data) -> void
{
  for (const auto& [analysis, transitions] : clock.get_transition_map()) {
    appendTransitionValues(name, analysis, transitions, data);
  }
}

auto appendClockSources(ista::Database& database, auto& clock, SdcClockData& data) -> void
{
  const auto& generated = clock.get_generated_clock_definition();
  const auto& kinds = generated.has_value() ? generated->target_kinds : clock.get_source_kinds();
  const auto& objects = clock.get_source_objects();
  std::set<std::string> declared_objects;
  for (std::size_t index = 0U; index < objects.size(); ++index) {
    const auto kind = index < kinds.size() ? objectKind(kinds[index]) : SdcObjectKind::kUnknown;
    addPinOrNet(database, kind, objects[index], data.constrained_nets);
    declared_objects.insert(objects[index]);
  }
  for (const auto& source_pin : clock.get_source_list()) {
    if (!declared_objects.contains(source_pin)) {
      addPinOrNet(database, SdcObjectKind::kPin, source_pin, data.constrained_nets);
    }
  }
  if (generated.has_value() && !generated->master_source.empty()) {
    addPinOrNet(database, objectKind(generated->master_source_kind), generated->master_source, data.constrained_nets);
  }
}

auto appendClockFacts(ista::Database& database, auto& sdc, SdcClockData& data) -> void
{
  for (auto& [name, clock] : sdc.get_clock_map()) {
    data.clocks.push_back(clockDeclaration(database, name, clock));
    if (clock.get_is_propagated()) {
      data.propagated_clocks.push_back({.kind = SdcObjectKind::kClock, .name = name});
    }
    appendClockTransitions(name, clock, data);
    appendClockSources(database, clock, data);
  }
}

}  // namespace

auto IstaConstraintReader::snapshot(ista::Database& database) -> SdcClockData
{
  SdcClockData data;
  auto& sdc = database.sdc();
  data.edit_constraints_resolved = true;
  data.dont_touch_insts = sdc.dontTouchInsts();
  data.dont_touch_nets = sdc.dontTouchNets();
  data.size_only_insts = sdc.sizeOnlyInsts();
  data.constrained_nets = data.dont_touch_nets;

  appendClockFacts(database, sdc, data);
  const auto derate = [&](bool clock_path, ista::AnalysisType analysis, ista::TransType transition) -> double {
    const auto value = sdc.timingDerates().factor(analysis, clock_path, transition, ista::DerateDelay::kCell);
    return std::isfinite(value) && value > 0.0 ? value : 1.0;
  };
  for (const auto analysis : {ista::AnalysisType::kMin, ista::AnalysisType::kMax}) {
    const auto analysis_index = analysis == ista::AnalysisType::kMin ? 0U : 1U;
    for (const auto transition : {ista::TransType::kRise, ista::TransType::kFall}) {
      const auto transition_index = transition == ista::TransType::kRise ? 0U : 1U;
      data.clock_path_derate.at(analysis_index).at(transition_index) = derate(true, analysis, transition);
      data.data_path_derate.at(analysis_index).at(transition_index) = derate(false, analysis, transition);
    }
  }
  for (const auto& [name, value] : sdc.get_case_analysis_map()) {
    data.case_analyses.push_back({.value = caseValue(value), .objects = {pinReference(database, name)}});
  }
  for (const auto& group : sdc.get_clock_group_list()) {
    SdcClockGroupType type = SdcClockGroupType::kAsynchronous;
    switch (group.get_type()) {
      case ista::TimingClockGroupType::kAsynchronous:
        type = SdcClockGroupType::kAsynchronous;
        break;
      case ista::TimingClockGroupType::kLogicallyExclusive:
        type = SdcClockGroupType::kLogicallyExclusive;
        break;
      case ista::TimingClockGroupType::kPhysicallyExclusive:
        type = SdcClockGroupType::kPhysicallyExclusive;
        break;
      case ista::TimingClockGroupType::kExclusive:
        type = SdcClockGroupType::kExclusive;
        break;
    }
    data.clock_groups.push_back(
        {.groups = group.get_groups(), .type = type, .allow_paths = group.get_allow_paths(), .name = group.get_name(), .comment = group.get_comment()});
  }
  for (const auto& uncertainty : sdc.get_clock_uncertainty_list()) {
    data.clock_uncertainties.push_back({.from_clocks = uncertainty.get_from_clocks(),
                                        .to_clocks = uncertainty.get_to_clocks(),
                                        .from_transition = transitionKind(uncertainty.get_from_trans_type()),
                                        .to_transition = transitionKind(uncertainty.get_to_trans_type()),
                                        .value_ns = uncertainty.get_value(),
                                        .setup = uncertainty.get_setup(),
                                        .hold = uncertainty.get_hold()});
  }
  for (const auto& [name, selectors] : sdc.clockPinConstraints()) {
    for (const auto& [clock, constraint] : selectors) {
      if (constraint.setup_uncertainty || constraint.hold_uncertainty) {
        data.pin_uncertainties.push_back({pinReference(database, name), clock, constraint.setup_uncertainty, constraint.hold_uncertainty});
      }
    }
  }
  for (const auto& exception : sdc.get_path_exception_list()) {
    SdcPathException fact{.type = exceptionType(exception.get_type()),
                          .from_objects = exceptionObjects(database, exception.get_from_objects()),
                          .through = {},
                          .to_objects = exceptionObjects(database, exception.get_to_objects()),
                          .from_transition = transitionKind(exception.get_from_trans_type()),
                          .to_transition = transitionKind(exception.get_to_trans_type()),
                          .setup_multiplier = exception.get_setup_multiplier(),
                          .hold_multiplier = exception.get_hold_multiplier(),
                          .delay_ns = exception.get_delay(),
                          .setup = exception.get_setup(),
                          .hold = exception.get_hold(),
                          .rise = exception.get_rise(),
                          .fall = exception.get_fall(),
                          .ignore_clock_latency = exception.get_ignore_clock_latency(),
                          .probe = exception.get_probe(),
                          .setup_use_end_clock = exception.get_setup_use_end_clock(),
                          .hold_use_end_clock = exception.get_hold_use_end_clock(),
                          .comment = exception.get_comment()};
    fact.through.reserve(exception.get_through_list().size());
    for (const auto& through : exception.get_through_list()) {
      fact.through.push_back({.objects = exceptionObjects(database, through.get_objects()), .transition = transitionKind(through.get_trans_type())});
    }
    data.path_exceptions.push_back(std::move(fact));
  }
  for (const auto& [net_name, load] : sdc.get_net_load_map()) {
    addPinOrNet(database, SdcObjectKind::kNet, net_name, data.constrained_nets);
  }
  for (const auto& [port_name, port_constraint] : sdc.get_port_constraint_map()) {
    if (!port_constraint.get_input_delay_list().empty()) {
      data.input_delay_ports.insert(objectName(database, SdcObjectKind::kPort, port_name));
    }
    if (port_constraint.get_has_load()) {
      addPinOrNet(database, SdcObjectKind::kPort, port_name, data.constrained_nets);
    }
    const auto append_delays = [&](const auto& delays, bool input) {
      for (const auto& delay : delays) {
        data.io_delays.push_back(
            {.port = {.kind = SdcObjectKind::kPort, .name = port_name},
             .clock_name = delay.get_clock_name(),
             .reference_pin = delay.get_reference_pin().empty() ? std::nullopt : std::optional{pinReference(database, delay.get_reference_pin())},
             .group_path = delay.get_group_path(),
             .delay_ns = delay.get_delay(),
             .transition = transitionKind(delay.get_trans_type()),
             .clock_transition = transitionKind(delay.get_clock_trans_type()),
             .input = input,
             .minimum = delay.get_analysis_type() == ista::AnalysisType::kMin,
             .level_sensitive = delay.get_level_sensitive(),
             .network_latency_included = delay.get_network_latency_included(),
             .source_latency_included = delay.get_source_latency_included()});
      }
    };
    append_delays(port_constraint.get_input_delay_list(), true);
    append_delays(port_constraint.get_output_delay_list(), false);
  }
  const auto fanout = sdc.get_max_fanout();
  if (fanout.has_value()) {
    data.electrical_limits.push_back(
        {.rule = SdcElectricalRule::kFanout, .scope = SdcElectricalScope::kDesign, .object_name = database.network().name(), .value = *fanout});
  }
  for (const auto& [name, value] : sdc.get_port_max_fanout_map()) {
    data.electrical_limits.push_back({.rule = SdcElectricalRule::kFanout, .scope = SdcElectricalScope::kPort, .object_name = name, .value = value});
    data.ignored.push_back("scoped_fanout_limit_not_applied_to_global_budget:" + name);
    addPinOrNet(database, SdcObjectKind::kPort, name, data.constrained_nets);
  }
  // iSTA has already converted SDC values through the main Liberty units to ns/pF.
  const auto& liberty = database.liberty();
  data.main_slew_range
      = {LibertySlewRange(liberty.get_slew_lower_threshold_pct_rise(), liberty.get_slew_upper_threshold_pct_rise(), liberty.get_slew_derate_from_library()),
         LibertySlewRange(liberty.get_slew_lower_threshold_pct_fall(), liberty.get_slew_upper_threshold_pct_fall(), liberty.get_slew_derate_from_library())};
  for (const auto& limit : sdc.electricalLimits().entries()) {
    data.electrical_limits.push_back(
        {.rule = limit.rule == ista::ElectricalRule::kTransition ? SdcElectricalRule::kTransition : SdcElectricalRule::kCapacitance,
         .scope = electricalScope(limit.object),
         .object_name = limit.object == ista::LimitObject::kPin ? objectName(database, SdcObjectKind::kPin, limit.name) : limit.name,
         .value = limit.value,
         .clock_path = limit.clock_path,
         .transition = transitionKind(limit.edge),
         .force = limit.force});
    if (limit.object == ista::LimitObject::kPort || limit.object == ista::LimitObject::kPin) {
      addPinOrNet(database, limit.object == ista::LimitObject::kPort ? SdcObjectKind::kPort : SdcObjectKind::kPin, limit.name, data.constrained_nets);
    }
    if (limit.object != ista::LimitObject::kDesign) {
      data.ignored.push_back("scoped_electrical_limit_not_applied_to_global_budget:" + limit.name);
    }
  }
  for (const auto& [key, factor] : sdc.timingDerates().entries()) {
    const auto& [analysis, clock_path, edge, delay_kind, object_kind, object_name, increment] = key;
    SdcDerateDelayKind mapped_delay = SdcDerateDelayKind::kCell;
    switch (delay_kind) {
      case ista::DerateDelay::kCell:
        mapped_delay = SdcDerateDelayKind::kCell;
        break;
      case ista::DerateDelay::kNet:
        mapped_delay = SdcDerateDelayKind::kNet;
        break;
      case ista::DerateDelay::kCheck:
        mapped_delay = SdcDerateDelayKind::kCheck;
        break;
      case ista::DerateDelay::kPeriod:
      case ista::DerateDelay::kWidth:
        continue;
    }
    SdcDerateObjectKind mapped_object = SdcDerateObjectKind::kDesign;
    switch (object_kind) {
      case ista::DerateObject::kDesign:
        mapped_object = SdcDerateObjectKind::kDesign;
        break;
      case ista::DerateObject::kHierarchy:
        mapped_object = SdcDerateObjectKind::kHierarchy;
        break;
      case ista::DerateObject::kLibCell:
        mapped_object = SdcDerateObjectKind::kLibCell;
        break;
      case ista::DerateObject::kCell:
        mapped_object = SdcDerateObjectKind::kCell;
        break;
      case ista::DerateObject::kNet:
        mapped_object = SdcDerateObjectKind::kNet;
        break;
    }
    data.timing_derates.push_back({.early = analysis == ista::AnalysisType::kMin,
                                   .clock_path = clock_path,
                                   .transition = transitionKind(edge),
                                   .delay_kind = mapped_delay,
                                   .object_kind = mapped_object,
                                   .object_name = object_name,
                                   .factor = factor,
                                   .increment = increment});
  }
  return data;
}

}  // namespace icts
