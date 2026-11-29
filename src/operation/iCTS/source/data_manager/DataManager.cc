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
 * @file DataManager.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-07-30
 * @brief CTS process-wide state ownership and stage coordination.
 */

#include "DataManager.hh"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

#include "ClockLayout.hh"
#include "Config.hh"
#include "ConstraintBudgets.hh"
#include "Design.hh"
#include "FastSTA.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "QOR.hh"
#include "Wrapper.hh"
#include "adapter/sdc/clock_trace/ClockTrace.hh"
#include "adapter/sdc/reader/IstaConstraintReader.hh"
#include "design/Clock.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "idm.h"
#include "toolkit/utility/Utility.hh"
#include "wire/ClockRouteSegmentRC.hh"

namespace icts {
namespace {

auto ensureDirectory(const std::filesystem::path& directory, std::string& error) -> bool
{
  std::error_code error_code;
  std::filesystem::create_directories(directory, error_code);
  if (!error_code) {
    return true;
  }
  error = "failed to create " + directory.string() + ": " + error_code.message();
  return false;
}

auto clockKindName(SdcClockDecl::Kind kind) -> const char*
{
  return kind == SdcClockDecl::Kind::kGenerated ? "generated" : "primary";
}

auto hasTimingConstraints(const SdcClockData& constraints) -> bool
{
  return !constraints.clocks.empty() || !constraints.case_analyses.empty() || !constraints.clock_transitions.empty() || !constraints.propagated_clocks.empty();
}

auto countTraceStatus(const ClockTraceSummary& summary, std::string_view status) -> std::size_t
{
  return static_cast<std::size_t>(std::ranges::count_if(summary.records, [status](const ClockTraceRecord& record) -> bool { return record.status == status; }));
}

auto electricalScopeName(SdcElectricalScope scope) -> const char*
{
  switch (scope) {
    case SdcElectricalScope::kDesign:
      return "design";
    case SdcElectricalScope::kPort:
      return "port";
    case SdcElectricalScope::kPin:
      return "pin";
    case SdcElectricalScope::kLibPin:
      return "lib-pin";
    case SdcElectricalScope::kClock:
      return "clock";
  }
  return "unknown";
}

auto electricalRuleName(SdcElectricalRule rule) -> const char*
{
  switch (rule) {
    case SdcElectricalRule::kFanout:
      return "max_fanout";
    case SdcElectricalRule::kTransition:
      return "max_transition (ns)";
    case SdcElectricalRule::kCapacitance:
      return "max_capacitance (pF)";
  }
  return "unknown";
}

auto designRuleSourceName(const ConstraintBudget& row) -> std::string
{
  if (row.rejected) {
    return "sdc rejected; " + std::string(row.configured ? "config" : "config default");
  }
  if (row.from_sdc) {
    return "sdc";
  }
  return row.configured ? "config" : "config default";
}

// SDC owns the electrical budgets: a design-scoped limit replaces the configured one
// and the loss is reported once per rule. The resolved values are written into the
// session configuration because that is the single object every consumer reads.
auto applyDesignRules(const std::vector<SdcElectricalLimit>& rules, Config& config) -> void
{
  LogTableRows rows;
  for (const auto& row : ApplyConstraintBudgets(rules, config)) {
    if (row.from_sdc) {
      CTSLOG.warn(Loc::current(), "CTS design rule ", row.rule, ": SDC ", row.value, " replaces the configured value.");
    } else if (row.rejected) {
      CTSLOG.warn(Loc::current(), "CTS design rule ", row.rule, ": the SDC limit is unusable; keeping ", row.value, ".");
    }
    rows.push_back({row.rule, ToLogTableCell(row.value), designRuleSourceName(row)});
  }
  EmitLogTable(Loc::current(), "CTS Design Rules", {"Rule", "Value", "Source"}, rows);
  LogTableRows scoped_rows;
  for (const auto& limit : rules) {
    if (limit.scope != SdcElectricalScope::kDesign) {
      scoped_rows.push_back({electricalRuleName(limit.rule), electricalScopeName(limit.scope), limit.object_name, ToLogTableCell(limit.value),
                             "not applied to global CTS budget"});
    }
  }
  if (!scoped_rows.empty()) {
    EmitLogTable(Loc::current(), "CTS Scoped Native Constraints", {"Rule", "Scope", "Object", "Value", "Application"}, scoped_rows);
  }
}

auto logRuntimeConfiguration(const Config& config, const Wrapper& wrapper, const std::string& config_file) -> void
{
  const auto& routing_layers = config.get_routing_layers();
  const auto routing_layer = routing_layers.empty() ? 0U : routing_layers.front();
  const auto dbu_per_um = wrapper.queryDbUnit();
  std::optional<ClockRouteSegmentRc> wire_rc = std::nullopt;
  const bool wire_rc_available = routing_layer > 0U && wrapper.is_layout_ready() && dbu_per_um.has_value();
  if (wire_rc_available) {
    wire_rc = wrapper.queryConfiguredClockRouteSegmentRc(config);
  }
  EmitLogTable(Loc::current(), "CTS Runtime Paths", {"Path", "Value"},
               {{"Configuration", config_file},
                {"Work Directory", config.get_work_dir()},
                {"Log File", config.get_log_file()},
                {"Statistics Directory", config.get_statistics_dir()},
                {"Visualization Directory", config.get_visualization_dir()}});

  EmitLogTable(Loc::current(), "Runtime Configuration", {"Option", "Value"},
               {{"Skew Bound (ns)", ToLogTableCell(config.get_skew_bound())},
                {"Maximum Fanout", ToLogTableCell(config.get_max_fanout())},
                {"Root Input Slew (ns)", ToLogTableCell(config.get_root_input_slew())},
                {"Maximum Sink Transition (ns)", ToLogTableCell(config.get_max_sink_tran())},
                {"Maximum Buffer Transition Configured", ToLogTableCell(config.has_max_buf_tran())},
                {"Maximum Buffer Transition (ns)", ToLogTableCell(config.get_max_buf_tran())},
                {"Maximum Capacitance Configured", ToLogTableCell(config.has_max_cap())},
                {"Maximum Capacitance (pF)", ToLogTableCell(config.get_max_cap())},
                {"Routing Layer", ToLogTableCell(routing_layer)},
                {"Routing Layer Count", ToLogTableCell(routing_layers.size())},
                {"Wire Width (um)", ToLogTableCell(config.get_wire_width())},
                {"Buffer Master Count", ToLogTableCell(config.get_buffer_types().size())}});

  EmitLogTable(Loc::current(), "Runtime Routing / Wire RC", {"Property", "Value"},
               {{"Routing Setup Source", "Runtime Configuration"},
                {"Routing Layer", ToLogTableCell(routing_layer)},
                {"Query Length (um)", "1"},
                {"DBU per um", wire_rc.has_value() ? ToLogTableCell(wire_rc->dbu_per_um) : "n/a"},
                {"Unit Resistance (ohm/um)", wire_rc.has_value() ? ToLogTableCell(wire_rc->resistance_per_um_ohm) : "n/a"},
                {"Unit Capacitance (pF/um)", wire_rc.has_value() ? ToLogTableCell(wire_rc->capacitance_per_um_pf) : "n/a"},
                {"Status", wire_rc_available ? "available" : "unavailable"}});
}

auto logClockTraceSummary(const SdcClockData& clock_data, const ClockTraceBuild& trace) -> void
{
  const auto accepted_count = countTraceStatus(trace.summary, "accepted");
  const auto trace_stop_count = countTraceStatus(trace.summary, "trace_stop");
  const auto ambiguous_count = countTraceStatus(trace.summary, "ambiguous");
  const auto rejected_count = countTraceStatus(trace.summary, "rejected");
  const auto skipped_count = countTraceStatus(trace.summary, "skipped");
  const auto known_count = accepted_count + trace_stop_count + ambiguous_count + rejected_count + skipped_count;
  const auto other_count = trace.summary.records.size() >= known_count ? trace.summary.records.size() - known_count : 0U;
  EmitLogTable(Loc::current(), "Clock Trace Overview", {"Metric", "Count"},
               {{"Clock Declarations", ToLogTableCell(clock_data.clocks.size())},
                {"Case Analysis Records", ToLogTableCell(clock_data.case_analyses.size())},
                {"Trace Records", ToLogTableCell(trace.summary.records.size())},
                {"Accepted Records", ToLogTableCell(accepted_count)},
                {"Accepted Target Nets", ToLogTableCell(trace.output.clock_targets.size())},
                {"Trace Stop Records", ToLogTableCell(trace_stop_count)},
                {"Ambiguous Records", ToLogTableCell(ambiguous_count)},
                {"Rejected Records", ToLogTableCell(rejected_count)},
                {"Skipped Records", ToLogTableCell(skipped_count)},
                {"Other Records", ToLogTableCell(other_count)},
                {"Unowned Clock-like Nets", ToLogTableCell(trace.summary.unowned_clock_like_records.size())}});

  LogTableRows ownership_rows;
  for (const auto& declaration : clock_data.clocks) {
    const auto record_count = static_cast<std::size_t>(
        std::ranges::count_if(trace.summary.records, [&declaration](const auto& record) -> bool { return record.clock_name == declaration.clock_name; }));
    const auto clock_accepted_count = static_cast<std::size_t>(std::ranges::count_if(trace.summary.records, [&declaration](const auto& record) -> bool {
      return record.clock_name == declaration.clock_name && record.status == "accepted";
    }));
    const auto target_count = static_cast<std::size_t>(
        std::ranges::count_if(trace.output.clock_targets, [&declaration](const auto& target) -> bool { return target.clock_name == declaration.clock_name; }));
    ownership_rows.push_back({declaration.clock_name, clockKindName(declaration.kind),
                              declaration.master_clock_name.empty() ? "n/a" : declaration.master_clock_name, ToLogTableCell(declaration.period_ns),
                              ToLogTableCell(declaration.period_resolved), ToLogTableCell(declaration.targets.size()),
                              ToLogTableCell(declaration.generated_sources.size()), ToLogTableCell(record_count), ToLogTableCell(clock_accepted_count),
                              ToLogTableCell(target_count), ToLogTableCell(declaration.is_virtual)});
  }
  EmitLogTable(Loc::current(), "SDC Clock Ownership Overview",
               {"Clock", "Kind", "Master", "Period (ns)", "Resolved", "Targets", "Sources", "Trace", "Accepted", "Nets", "Virtual"}, ownership_rows);
}

auto logDesignDistribution(const Design& design) -> void
{
  std::map<InstType, std::size_t> inst_type_counts;
  for (const auto* inst : design.get_insts()) {
    if (inst != nullptr) {
      ++inst_type_counts[inst->get_type()];
    }
  }
  EmitLogTable(Loc::current(), "CTS Inst Classification Summary", {"Class", "Count"},
               {{"Total", ToLogTableCell(design.get_insts().size())},
                {"Buffer", ToLogTableCell(inst_type_counts[InstType::kBuffer])},
                {"Inverter", ToLogTableCell(inst_type_counts[InstType::kInverter])},
                {"Flip-flop", ToLogTableCell(inst_type_counts[InstType::kFlipFlop])},
                {"Latch", ToLogTableCell(inst_type_counts[InstType::kLatch])},
                {"Clock Gate", ToLogTableCell(inst_type_counts[InstType::kClockGate])},
                {"Mux", ToLogTableCell(inst_type_counts[InstType::kMux])},
                {"Clock Logic", ToLogTableCell(inst_type_counts[InstType::kClockLogic])},
                {"Boundary Load", ToLogTableCell(inst_type_counts[InstType::kBoundaryLoad])},
                {"Macro Block", ToLogTableCell(inst_type_counts[InstType::kMacroBlock])},
                {"Unknown", ToLogTableCell(inst_type_counts[InstType::kUnknown])}});

  std::size_t total_sinks = 0U;
  LogTableRows distribution_rows;
  for (const auto* clock : design.get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    std::map<InstType, std::size_t> sink_type_counts;
    for (const auto* load : clock->get_loads()) {
      if (load != nullptr && load->get_inst() != nullptr) {
        ++sink_type_counts[load->get_inst()->get_type()];
      }
    }
    std::size_t ignore_load_count = 0U;
    std::set<const Net*> counted_nets;
    const auto count_ignore_loads = [&](const Net* net) -> void {
      if (net != nullptr && counted_nets.insert(net).second) {
        ignore_load_count += net->get_ignore_loads().size();
      }
    };
    count_ignore_loads(clock->get_clock_source_net());
    for (const auto* net : clock->get_nets()) {
      count_ignore_loads(net);
    }
    total_sinks += clock->get_loads().size();
    const auto sequential_sinks = sink_type_counts[InstType::kFlipFlop] + sink_type_counts[InstType::kLatch];
    const auto physical_propagation_boundaries = static_cast<std::size_t>(std::ranges::count_if(clock->get_loads(), [clock](const Pin* load) -> bool {
      const auto* inst = load == nullptr ? nullptr : load->get_inst();
      return inst != nullptr && (inst->is_buffer() || inst->is_inverter()) && clock->findPropagationArc(inst) == nullptr;
    }));
    const auto boundary_sinks = sink_type_counts[InstType::kClockGate] + sink_type_counts[InstType::kMux] + sink_type_counts[InstType::kClockLogic]
                                + sink_type_counts[InstType::kBoundaryLoad] + physical_propagation_boundaries;
    const auto propagation_sinks = clock->get_propagation_arcs().size();
    distribution_rows.push_back({clock->get_clock_name(), clock->get_clock_net_name(), ToLogTableCell(clock->get_clock_period_ns()),
                                 clock->get_clock_period_source(), ToLogTableCell(clock->get_nets().size()), ToLogTableCell(clock->get_insts().size()),
                                 ToLogTableCell(clock->get_loads().size()), ToLogTableCell(sequential_sinks),
                                 ToLogTableCell(sink_type_counts[InstType::kMacroBlock]), ToLogTableCell(boundary_sinks), ToLogTableCell(propagation_sinks),
                                 ToLogTableCell(ignore_load_count)});
  }
  distribution_rows.push_back({"TOTAL", "-", "-", "-", ToLogTableCell(design.get_nets().size()), ToLogTableCell(design.get_insts().size()),
                               ToLogTableCell(total_sinks), "-", "-", "-", "-", "-"});
  EmitLogTable(Loc::current(), "Clock Distribution Overview",
               {"Clock", "Net", "Period", "Source", "Nets", "Insts", "Sinks", "Seq", "Macro", "Boundary", "Propagation", "Ignore"}, distribution_rows);
}

}  // namespace

std::unique_ptr<DataManager> DataManager::_instance;

DataManager::DataManager([[maybe_unused]] ConstructionKey construction_key) : _design(std::make_unique<Design>())
{
}

void DataManager::initInst()
{
  if (_instance == nullptr) {
    _instance = std::make_unique<DataManager>(ConstructionKey{});
  }
}

auto DataManager::getInst() -> DataManager&
{
  if (_instance == nullptr) {
    CTSLOG.error(Loc::current(), "The CTS DataManager instance is not initialized.");
  }
  return *_instance;
}

auto DataManager::setDesignSource(std::shared_ptr<CtsDesignSource> source) -> void
{
  _design_source = std::move(source);
}

void DataManager::destroyInst()
{
  _instance = nullptr;
}

auto DataManager::okStatus(std::string message) -> DataManagerStatus
{
  return DataManagerStatus{.code = DataManagerStatusCode::kOk, .message = std::move(message), .diagnostics = {}, .graph_issues = {}};
}

auto DataManager::failureStatus(DataManagerStatusCode code, std::string message) -> DataManagerStatus
{
  return DataManagerStatus{.code = code, .message = std::move(message), .diagnostics = {}, .graph_issues = {}};
}

auto DataManager::makeClockGraphFailureStatus(DataManagerStatusCode code, std::string message, const ClockDAG& clock_dag) -> DataManagerStatus
{
  DataManagerStatus status{.code = code, .message = std::move(message), .diagnostics = {}, .graph_issues = clock_dag.get_issues()};
  status.diagnostics.reserve(status.graph_issues.size());
  for (const auto& issue : status.graph_issues) {
    status.diagnostics.push_back(FormatClockGraphIssue(issue));
  }
  if (!status.diagnostics.empty()) {
    status.message += ": " + status.diagnostics.front();
  }
  return status;
}

auto DataManager::input(const DataManagerInput& input_data) -> DataManagerStatus
{
  Monitor monitor;
  CTSLOG.info(Loc::current(), "Starting CTS data input...");
  reset();

  const bool config_loaded = _config.init(input_data.config_file);
  const auto with_config_warnings = [&](DataManagerStatus status) {
    const auto& warnings = _config.get_warnings();
    status.diagnostics.insert(status.diagnostics.end(), warnings.begin(), warnings.end());
    return status;
  };
  const auto work_dir = std::filesystem::path(input_data.work_dir.empty() ? _config.get_work_dir() : input_data.work_dir);
  _config.set_work_dir(work_dir.string());
  _config.set_log_file((work_dir / "cts.log").string());
  _config.set_visualization_dir((work_dir / "visualization").string());
  _config.set_statistics_dir((work_dir / "statistics").string());

  std::string directory_error;
  if (!ensureDirectory(work_dir, directory_error) || !ensureDirectory(_config.get_visualization_dir(), directory_error)
      || !ensureDirectory(_config.get_statistics_dir(), directory_error)) {
    _state = CTSRunState::kFailed;
    CTSLOG.warn(Loc::current(), "CTS data input failed: ", directory_error);
    return with_config_warnings(failureStatus(DataManagerStatusCode::kConfigError, directory_error));
  }
  CTSLOG.openLogFileStream(_config.get_log_file());

  if (!config_loaded) {
    _state = CTSRunState::kFailed;
    CTSLOG.warn(Loc::current(), "CTS data input failed for config file ", input_data.config_file, ": ", _config.get_last_error());
    return with_config_warnings(failureStatus(DataManagerStatusCode::kConfigError, _config.get_last_error()));
  }

  if (_design_source != nullptr) {
    if (!_design_source->isDesignReady() || !_design_source->isLayoutReady()) {
      _state = CTSRunState::kFailed;
      CTSLOG.warn(Loc::current(), "CTS design source is not ready.");
      return failureStatus(DataManagerStatusCode::kExternalDataError, "cts_design_source_not_ready");
    }
    _wrapper.init(_design_source);
  } else {
    auto* idb_builder = dmInst->get_idb_builder();
    if (idb_builder == nullptr) {
      _state = CTSRunState::kFailed;
      CTSLOG.warn(Loc::current(), "CTS data input failed because the iDB builder is unavailable.");
      return failureStatus(DataManagerStatusCode::kExternalDataError, "iDB builder is unavailable.");
    }
    _wrapper.init(idb_builder);
  }
  logRuntimeConfiguration(_config, _wrapper, input_data.config_file);

  auto status = readClockData();
  if (status.ok()) {
    status = initializeTiming();
  }
  if (!status.ok()) {
    releaseTimingContexts(_timing_contexts);
    _fast_sta.reset();
    _timing_constraints = {};
    (*_design).reset();
    _wrapper.clearCtsBindings();
    _state = CTSRunState::kFailed;
    return with_config_warnings(std::move(status));
  }

  _state = CTSRunState::kInputReady;
  CTSLOG.info(Loc::current(), "CTS data input completed with ", _design->get_clocks().size(), " clock(s)", monitor.getStatsInfo());
  return with_config_warnings(std::move(status));
}

auto DataManager::readClockData() -> DataManagerStatus
{
  SdcClockData sdc_clock_data;
  if (_design_source != nullptr) {
    sdc_clock_data = _design_source->readClockData(_config.get_work_dir());
  } else if (!dmInst->get_config().get_sdc_path().empty()) {
    // Populate the shared raw Liberty generation once; native STA reuses it.
    static_cast<void>(_wrapper.queryLibertyRevision());
    sdc_clock_data = IstaConstraintReader::read(_config.get_work_dir());
  }
  if (!sdc_clock_data.ok()) {
    auto status = failureStatus(DataManagerStatusCode::kExternalDataError, "sdc_constraints_rejected");
    status.diagnostics = std::move(sdc_clock_data.diagnostics);
    bool first_diagnostic = true;
    for (const auto& diagnostic : status.diagnostics) {
      status.message += first_diagnostic ? ": " : "; ";
      status.message += diagnostic;
      first_diagnostic = false;
    }
    return status;
  }
  Monitor trace_monitor;
  // The design rules are settled before anything downstream reads a budget, because
  // SDC is their authority and the configuration is only the fallback.
  applyDesignRules(sdc_clock_data.electrical_limits, _config);
  LogTableRows clock_transition_rows;
  for (const auto& row : ApplyClockTransitionBudgets(sdc_clock_data.clock_transitions, _config)) {
    if (row.from_sdc) {
      CTSLOG.info(Loc::current(), "CTS clock transition budget: clock=", row.clock_name, " SDC ", row.value_ns, " ns.");
    } else if (row.rejected) {
      CTSLOG.warn(Loc::current(), "CTS clock transition budget for clock=", row.clock_name,
                  " is edge-specific, conflicting, or invalid; retaining the configured construction limit.");
    }
    clock_transition_rows.push_back({row.clock_name, ToLogTableCell(row.value_ns), row.from_sdc ? "sdc" : "not applied"});
  }
  if (!clock_transition_rows.empty()) {
    EmitLogTable(Loc::current(), "CTS Clock Transition Budgets", {"Clock", "Value (ns)", "Source"}, clock_transition_rows);
  }
  std::set<std::string> traceable_clock_names;
  std::map<std::string, double> period_by_clock;
  std::map<std::string, bool> period_resolved_by_clock;
  for (const auto& clock_decl : sdc_clock_data.clocks) {
    if (clock_decl.clock_name.empty()) {
      continue;
    }
    if (!clock_decl.is_virtual) {
      traceable_clock_names.insert(clock_decl.clock_name);
    }
    period_by_clock[clock_decl.clock_name] = clock_decl.period_ns;
    period_resolved_by_clock[clock_decl.clock_name] = clock_decl.period_resolved;
  }

  std::vector<ClockTraceClockTarget> clock_targets;
  ClockTraceBuild trace;
  if (!sdc_clock_data.clocks.empty()) {
    trace = _wrapper.traceSdcClocks(SdcClockTraceInput{
        .clock_data = &sdc_clock_data,
        .max_fanout = _config.get_max_fanout(),
    });
    // A stage whose select is not pinned can be driven by more than one declared clock.
    // Ownership stays with the primary clock, but the tree downstream of that stage must
    // satisfy the tightest clock that can reach it, so its budget is taken from the
    // candidates the trace recorded stopping there.
    for (const auto& record : trace.summary.records) {
      // The transition's own reason lands in `target_kind`; `reason` carries the reader's
      // classification of the stop.
      if (record.status != "trace_stop" || record.target_kind != "clock_mux_select_undecidable_generated_clock" || record.net_name.empty()) {
        continue;
      }
      const auto candidate = period_by_clock.find(record.clock_name);
      if (candidate == period_by_clock.end() || candidate->second <= 0.0) {
        continue;
      }
      // The owner of a net is the clock that accepted it; a clock target's `clock_net_name`
      // is the clock's own source net, which is a different net.
      for (const auto& accepted : trace.summary.records) {
        if (accepted.status != "accepted" || accepted.net_name != record.net_name || accepted.clock_name == record.clock_name) {
          continue;
        }
        auto& owner_period = period_by_clock[accepted.clock_name];
        if (owner_period > 0.0 && candidate->second < owner_period) {
          // fast_sta reads the declaration's period, synthesis reads the Clock's: tighten
          // both, or the two models disagree about the same clock.
          for (auto& declaration : sdc_clock_data.clocks) {
            if (declaration.clock_name == accepted.clock_name) {
              declaration.period_ns = candidate->second;
            }
          }
          CTSLOG.warn(Loc::current(), "CTS data input: clock \"", accepted.clock_name, "\" budget tightened to ", candidate->second, " ns by \"",
                      record.clock_name, "\" reaching \"", record.net_name, "\".");
          owner_period = candidate->second;
        }
      }
    }
    logClockTraceSummary(sdc_clock_data, trace);
    if (!trace.ok()) {
      CTSLOG.warn(Loc::current(), "CTS data input rejected SDC clock ownership: ", trace.message);
      return failureStatus(DataManagerStatusCode::kExternalDataError, trace.message);
    }
    clock_targets = trace.output.clock_targets;
    std::set<std::string> accepted_clock_names;
    for (const auto& target : clock_targets) {
      accepted_clock_names.insert(target.clock_name);
    }
    for (const auto& clock_name : traceable_clock_names) {
      if (!accepted_clock_names.contains(clock_name)) {
        // Name what the trace actually saw, so an unreachable clock is diagnosable from
        // the log instead of only from its count.
        for (const auto& record : trace.summary.records) {
          if (record.clock_name == clock_name) {
            CTSLOG.warn(Loc::current(), "  ", clock_name, " trace record: status=", record.status, " net=", record.net_name, " kind=", record.target_kind,
                        " reason=", record.reason);
          }
        }
        // A declared clock with no reachable clock sink needs no tree: it may be a
        // reference or generated clock whose only load is a macro. Report what the trace
        // saw and keep going, as long as some clock is still traceable.
        CTSLOG.warn(Loc::current(), "CTS data input found no target net for SDC clock \"", clock_name, "\"; it will not be synthesized.");
      }
    }
    if (accepted_clock_names.empty()) {
      CTSLOG.warn(Loc::current(), "CTS data input found no traceable SDC clock with a target net.");
      return failureStatus(DataManagerStatusCode::kExternalDataError, "clock_trace_no_targets");
    }
  } else {
    logClockTraceSummary(sdc_clock_data, trace);
  }

  const auto input_trace_s = trace_monitor.getElapsedSeconds();
  if (!clock_targets.empty() && !_wrapper.readTraceClockTargets(*_design, clock_targets)) {
    return failureStatus(DataManagerStatusCode::kExternalDataError, "clock_materialization_failed");
  }
  _design->applyEditConstraints(sdc_clock_data);
  if (!sdc_path.empty()) {
    CTSLOG.info(Loc::current(), "CTS SDC edit constraints: resolved=", sdc_clock_data.edit_constraints_resolved,
                ", dont_touch_insts=", sdc_clock_data.dont_touch_insts.size(), ", size_only_insts=", sdc_clock_data.size_only_insts.size(),
                ", dont_touch_nets=", sdc_clock_data.dont_touch_nets.size(), ", constrained_nets=", sdc_clock_data.constrained_nets.size());
    for (const auto& diagnostic : sdc_clock_data.diagnostics) {
      CTSLOG.info(Loc::current(), diagnostic);
    }
  }

  const auto input_materialization_s = trace_monitor.getElapsedSeconds() - input_trace_s;
  Monitor dag_monitor;
  if (!_design->rebuildClockDAG()) {
    return makeClockGraphFailureStatus(DataManagerStatusCode::kExternalDataError, "clock_input_graph_invalid", _design->get_clock_dag());
  }
  CTSLOG.info(Loc::current(), "CTS input clock stages: trace_s=", input_trace_s, ", materialization_s=", input_materialization_s,
              ", dag_s=", dag_monitor.getElapsedSeconds());
  for (const auto* clock : _design->get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    if (const auto* source_net = clock->get_clock_source_net(); source_net != nullptr && _wrapper.isPreexistingRoutedNet(source_net->get_name())) {
      return failureStatus(DataManagerStatusCode::kExternalDataError, "preexisting_routed_clock_net_unsupported:" + source_net->get_name());
    }
    if (!clock->get_clock_net_name().empty() && _wrapper.isPreexistingRoutedNet(clock->get_clock_net_name())) {
      return failureStatus(DataManagerStatusCode::kExternalDataError, "preexisting_routed_clock_net_unsupported:" + clock->get_clock_net_name());
    }
    for (const auto* net : clock->get_nets()) {
      if (net != nullptr && _wrapper.isPreexistingRoutedNet(net->get_name())) {
        return failureStatus(DataManagerStatusCode::kExternalDataError, "preexisting_routed_clock_net_unsupported:" + net->get_name());
      }
    }
  }

  for (auto* clock : _design->get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    const auto period_iter = period_by_clock.find(clock->get_clock_name());
    const auto resolved_iter = period_resolved_by_clock.find(clock->get_clock_name());
    const bool period_resolved = resolved_iter == period_resolved_by_clock.end() || resolved_iter->second;
    if (period_iter != period_by_clock.end() && period_iter->second > 0.0 && period_resolved) {
      clock->set_clock_period_ns(period_iter->second);
      clock->set_clock_period_source("sdc");
    }
  }
  logDesignDistribution(*_design);
  _timing_constraints = std::move(sdc_clock_data);
  CTSLOG.info(Loc::current(), "CTS input clock preparation: wall_s=", trace_monitor.getElapsedSeconds(), ", cpu_s=", trace_monitor.getCPUSeconds());
  return okStatus("CTS input data is ready.");
}

auto DataManager::initializeTiming() -> DataManagerStatus
{
  // An explicitly empty SDC is a valid no-clock session, not an unavailable model.
  if (!hasTimingConstraints(_timing_constraints)) {
    return okStatus("CTS input has no timing constraints.");
  }
  const auto dbu_per_um = _wrapper.queryDbUnit();
  const auto& routing_layers = _config.get_routing_layers();
  const auto root_slew_ns = _config.get_root_input_slew();
  const auto max_sink_tran_ns = _config.get_max_sink_tran();
  if (!dbu_per_um.has_value() || *dbu_per_um <= 0 || routing_layers.empty() || routing_layers.front() == 0U
      || routing_layers.front() > static_cast<unsigned>(std::numeric_limits<int>::max()) || !std::isfinite(root_slew_ns) || root_slew_ns < 0.0
      || !std::isfinite(max_sink_tran_ns) || max_sink_tran_ns < 0.0
      || (_config.has_max_cap() && (!std::isfinite(_config.get_max_cap()) || _config.get_max_cap() <= 0.0))) {
    return failureStatus(DataManagerStatusCode::kExternalDataError, "fast_sta_environment_unavailable");
  }
  auto technology = _wrapper.queryClockWireTechnology(static_cast<int>(routing_layers.front()), routing_layers);
  _fast_sta.bindEnvironment(FastStaEnvironment{
      .wrapper = &_wrapper,
      .dbu_per_um = *dbu_per_um,
      .routing_layer = static_cast<int>(routing_layers.front()),
      .clock_layers = routing_layers,
      .wire_width_um = _config.get_wire_width() > 0.0 ? std::optional<double>{_config.get_wire_width()} : std::nullopt,
      .root_input_slew_ns = root_slew_ns,
      .max_cap_pf = _config.has_max_cap() ? std::optional<double>{_config.get_max_cap()} : std::nullopt,
      .sdc_max_cap_pf = _config.has_sdc_max_cap() ? std::optional<double>{_config.get_sdc_max_cap_pf()} : std::nullopt,
      .max_fanout_count = _config.get_max_fanout() > 0U ? std::optional<std::size_t>{_config.get_max_fanout()} : std::nullopt,
      .max_buf_tran_ns = _config.get_max_buf_tran(),
      .max_sink_tran_ns = max_sink_tran_ns,
      .sdc_max_transition_ns = _config.has_sdc_max_transition() ? std::optional<double>{_config.get_sdc_max_transition_ns()} : std::nullopt,
      .sdc_clock_transitions_ns = _config.get_sdc_clock_transitions(),
      .max_fanout = static_cast<double>(_config.get_max_fanout()),
      .worker_count = Wrapper::queryParallelWorkerCount(),
      .clock_wire_technology = technology ? std::make_shared<const ClockWireTechnology>(std::move(*technology)) : nullptr,
  });
  Monitor graph_monitor;
  // External sources resolve the model layer and optional physical anchor.
  // The legacy wrapper retains its platform configuration.
  _timing_graph = _wrapper.collectTimingGraph(routing_layers.front(), _config.get_routing_layer_1st());
  const double graph_wall_s = graph_monitor.getElapsedSeconds();
  const double graph_cpu_s = graph_monitor.getCPUSeconds();
  if (!_timing_graph->complete()) {
    return failureStatus(DataManagerStatusCode::kExternalDataError, "fast_sta_graph_unavailable:" + _timing_graph->diagnostic);
  }
  const auto& graph = *_timing_graph;
  CTSLOG.info(Loc::current(), "FastSTA timing graph: nodes=", graph.nodes.size(), ", nets=", graph.nets.size(), ", arcs=", graph.arcs.size(),
              ", launches=", graph.launches.size(), ", checks=", graph.checks.size(), ", graph_construction_runtime_s=", graph.graph_construction_runtime_s,
              ", logic_rc_construction_runtime_s=", graph.logic_rc_construction_runtime_s, ", snapshot_wall_s=", graph_wall_s, ", snapshot_cpu_s=", graph_cpu_s,
              ", phase=pre_synthesis.");
  if (graph.signal_routing_authority.complete() && graph.signal_routing_authority.horizontal.has_value()
      && graph.signal_routing_authority.vertical.has_value()) {
    const auto& horizontal = *graph.signal_routing_authority.horizontal;
    const auto& vertical = *graph.signal_routing_authority.vertical;
    CTSLOG.info(Loc::current(), "FastSTA signal routing RC: layers[h/v]=", horizontal.name, "/", vertical.name,
                ", unit_r_ohm_per_um[h/v]=", horizontal.resistance_ohm_per_um, "/", vertical.resistance_ohm_per_um,
                ", unit_c_pf_per_um[h/v]=", horizontal.capacitance_pf_per_um, "/", vertical.capacitance_pf_per_um, ".");
  }
  const auto status = buildTimingContexts(*_design, _clock_layout, true, _timing_contexts);
  if (!status.ok()) {
    releaseTimingContexts(_timing_contexts);
    return failureStatus(DataManagerStatusCode::kExternalDataError, "fast_sta_initial_timing_failed:" + status.message);
  }
  (void) Utility::releaseMemory();
  return okStatus("FastSTA initial clock timing and power are ready.");
}

namespace {

auto canShareClockScopes(const std::vector<Clock*>& clocks, const SdcClockData& constraints) -> bool
{
  std::unordered_set<std::string_view> names;
  return clocks.size() > 1U && std::ranges::all_of(clocks, [&](const Clock* clock) {
           return clock != nullptr && names.insert(clock->get_clock_name()).second
                  && std::ranges::count(constraints.clocks, clock->get_clock_name(), &SdcClockDecl::clock_name) == 1;
         });
}

}  // namespace

auto DataManager::buildTimingContexts(const Design& design, const ClockLayout& clock_layout, bool require_power, TimingContextSet& contexts)
    -> DataManagerStatus
{
  TimingContextSet candidate;
  const auto& clocks = design.get_clocks();
  if (canShareClockScopes(clocks, _timing_constraints)) {
    const auto shared = _fast_sta.buildContext({.clock = clocks.front(),
                                                .constraints = &_timing_constraints,
                                                .require_power = require_power,
                                                .committed_design = &design,
                                                .committed_layout = &clock_layout,
                                                .propagate_all_clocks = true,
                                                .read_live_timing_graph = true,
                                                .defer_logic_timing = true,
                                                .use_design_clock_order = true,
                                                .collect_clock_scopes = true});
    if (!shared.ok() || !shared.context_id) {
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_shared_candidate_rejected:" + shared.failure_reason);
    }
    const auto owner = *shared.context_id;
    std::unordered_set<std::string_view> physical_clocks;
    for (std::size_t index = 0; index < clocks.size(); ++index) {
      const auto* clock = clocks[index];
      physical_clocks.insert(clock->get_clock_name());
      candidate.clocks.emplace(std::pair{clock->get_clock_name(), clock->get_clock_net_name()},
                               index == 0U ? owner : _fast_sta.makeClockScopeHandle(owner, index));
    }
    const bool has_declarations
        = std::ranges::any_of(_timing_constraints.clocks, [&](const auto& clock) { return !physical_clocks.contains(clock.clock_name); });
    if (!_fast_sta.prepareClockScopes(owner, has_declarations)) {
      releaseTimingContexts(candidate);
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_shared_clock_scopes_unavailable");
    }
    if (has_declarations) {
      const auto declaration = _fast_sta.makeClockScopeHandle(owner, clocks.size());
      for (const auto& clock : _timing_constraints.clocks) {
        if (!physical_clocks.contains(clock.clock_name)) {
          candidate.clocks.emplace(std::pair{clock.clock_name, std::string{}}, declaration);
        }
      }
    }
    CTSLOG.info(Loc::current(), "FastSTA shared input timing graph: physical_scopes=", clocks.size(), ", declaration_scope=", has_declarations, ".");
    contexts = std::move(candidate);
    return okStatus("CTS timing candidates are valid.");
  }
  std::optional<FastStaContextId> declaration_context;
  const FastStaContext* live_graph_source = nullptr;
  auto build_one = [&](const Clock* clock, const FastStaClockRouteGeometry* geometry, const std::string& name) -> DataManagerStatus {
    if (clock == nullptr && !name.empty() && declaration_context) {
      candidate.clocks.emplace(std::pair{name, std::string{}}, *declaration_context);
      return okStatus("CTS declaration shares its timing context.");
    }
    Monitor build_monitor;
    const auto result = _fast_sta.buildContextImpl(
        FastStaBuildInput{
            .clock = clock,
            .route_geometry = geometry,
            .constraints = &_timing_constraints,
            .require_power = require_power,
            .committed_design = &design,
            .committed_layout = &clock_layout,
            .propagate_all_clocks = true,
            .read_live_timing_graph = true,
            .defer_logic_timing = clock != nullptr || !clocks.empty(),
        },
        std::nullopt, std::nullopt, live_graph_source);
    CTSLOG.info(Loc::current(), "FastSTA complete context build: clock=", name.empty() ? "unclocked" : name, ", require_power=", require_power,
                ", wall_s=", build_monitor.getElapsedSeconds(), ", cpu_s=", build_monitor.getCPUSeconds(), ", success=", result.ok(), ".");
    if (!result.ok()) {
      releaseTimingContexts(candidate);
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_candidate_rejected:" + name + ":" + result.failure_reason);
    }
    if (live_graph_source == nullptr) {
      // All scopes in this batch read the same pre-synthesis iDB and Liberty
      // generation. Keep the first physical clock's canonical node IDs.
      live_graph_source = _fast_sta.queryContext(*result.context_id);
    }
    if (name.empty()) {
      candidate.unclocked = result.context_id;
    } else {
      candidate.clocks.emplace(std::pair{name, clock == nullptr ? std::string{} : clock->get_clock_net_name()}, *result.context_id);
      if (clock == nullptr) {
        declaration_context = result.context_id;
      }
    }
    return okStatus("CTS timing candidate is valid.");
  };
  for (std::size_t index = 0; index < clocks.size(); ++index) {
    const auto* clock = clocks.at(index);
    if (clock == nullptr || clock->get_clock_name().empty() || candidate.clocks.contains(std::pair{clock->get_clock_name(), clock->get_clock_net_name()})) {
      releaseTimingContexts(candidate);
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_clock_identity_invalid");
    }
    const auto geometry = FastSTA::collectClockRouteGeometry(clock_layout, index);
    if (!geometry.clock_nets.empty() && (geometry.design_dbu_per_um <= 0 || geometry.design_dbu_per_um != _wrapper.queryDbUnit().value_or(0))) {
      releaseTimingContexts(candidate);
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_route_geometry_dbu_mismatch");
    }
    auto status = build_one(clock, geometry.clock_nets.empty() ? nullptr : &geometry, clock->get_clock_name());
    if (!status.ok()) {
      return status;
    }
  }
  for (const auto& declaration : _timing_constraints.clocks) {
    if (!std::ranges::any_of(candidate.clocks, [&](const auto& entry) -> bool { return entry.first.first == declaration.clock_name; })) {
      // A declaration with no materialized clock has no tree of its own: it is virtual,
      // or it is a reference clock whose only load is a macro, which the trace reports and
      // leaves untraced. Its constraints still apply, so it takes the same
      // declaration-scoped context a virtual clock takes. A clock that should have been
      // materialized and was not has already failed the materialization step.
      if (!declaration.is_virtual) {
        CTSLOG.warn(Loc::current(), "FastSTA: clock \"", declaration.clock_name, "\" has no materialized tree; building a declaration-scoped context.");
      }
      auto status = build_one(nullptr, nullptr, declaration.clock_name);
      if (!status.ok()) {
        return status;
      }
    }
  }
  if (candidate.clocks.empty()) {
    auto status = build_one(nullptr, nullptr, {});
    if (!status.ok()) {
      return status;
    }
  }
  contexts = std::move(candidate);
  return okStatus("CTS timing candidates are valid.");
}

auto DataManager::prepareTimingContexts(const Design& design, const ClockLayout& clock_layout, TimingContextSet& contexts,
                                        ScopedFastStaContext* reusable_routes, ScopedFastStaContext* verified_timing) -> DataManagerStatus
{
  if (_timing_contexts.clocks.empty() && !_timing_contexts.unclocked) {
    return design.get_clocks().empty() && !hasTimingConstraints(_timing_constraints)
               ? okStatus("CTS has no timing contexts to synchronize.")
               : failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_initial_context_unavailable");
  }
  for (const auto* clock : design.get_clocks()) {
    if (clock == nullptr || !_timing_contexts.clocks.contains({clock->get_clock_name(), clock->get_clock_net_name()})) {
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_synthesis_clock_identity_changed");
    }
  }
  TimingContextSet candidate;
  const auto& clocks = design.get_clocks();
  if (verified_timing != nullptr) {
    if (const auto id = verified_timing->id(); id && clocks.size() == 1U && _timing_contexts.clocks.size() == 1U && !_timing_contexts.unclocked) {
      const auto* owner = clocks.front();
      // The gate hold transaction has already measured this topology with
      // power enabled. The standard synchronization checks exact input
      // identity before it can reuse the pending publication.
      const auto result = _fast_sta.synchronizeClockContext(*id,
                                                            {.clock = owner,
                                                             .constraints = &_timing_constraints,
                                                             .require_power = true,
                                                             .committed_design = &design,
                                                             .committed_layout = &clock_layout,
                                                             .propagate_all_clocks = true},
                                                            reusable_routes == nullptr ? std::nullopt : reusable_routes->id());
      if (result.ok()) {
        if (const auto released = verified_timing->release()) {
          candidate.clocks.emplace(std::pair{owner->get_clock_name(), owner->get_clock_net_name()}, *released);
          CTSLOG.info(Loc::current(), "FastSTA synthesis commit reused gate hold timing");
          contexts = std::move(candidate);
          return okStatus("CTS clock topology and affected timing prepared.");
        }
      }
    }
    verified_timing->reset();
  }
  const bool multi_clock = clocks.size() > 1U;
  // Declared clocks have one unambiguous set of sources and timing constraints
  // across the physical views. Keep the resident graph in one transaction.
  const bool share_scopes = canShareClockScopes(clocks, _timing_constraints);
  if (share_scopes) {
    const auto* owner = clocks.front();
    const auto source = _timing_contexts.clocks.at({owner->get_clock_name(), owner->get_clock_net_name()});
    const auto pending = _fast_sta.beginContextTransaction(source);
    if (!pending.ok() || !pending.context_id) {
      return failureStatus(DataManagerStatusCode::kCommitError, pending.failure_reason);
    }
    const auto declarations = std::ranges::any_of(_timing_contexts.clocks, [](const auto& entry) { return entry.first.second.empty(); });
    const auto id = *pending.context_id;
    const auto update
        = _fast_sta.synchronizeClockContextImpl(id,
                                                {.clock = owner,
                                                 .constraints = &_timing_constraints,
                                                 .require_power = true,
                                                 .committed_design = &design,
                                                 .committed_layout = &clock_layout,
                                                 .propagate_all_clocks = true,
                                                 .use_design_clock_order = true,
                                                 .collect_clock_scopes = true},
                                                reusable_routes == nullptr ? std::nullopt : reusable_routes->id(), {}, true, nullptr, reusable_routes);
    if (!update.ok() || !_fast_sta.prepareClockScopes(id, declarations)) {
      (void) _fast_sta.discardContextTransaction(id);
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_shared_synthesis_sync_failed:" + update.failure_reason);
    }
    for (std::size_t index = 0; index < clocks.size(); ++index) {
      const auto* clock = clocks[index];
      const auto scope_id = index == 0U ? id : _fast_sta.makeClockScopeHandle(id, index);
      candidate.clocks.emplace(std::pair{clock->get_clock_name(), clock->get_clock_net_name()}, scope_id);
    }
    if (declarations) {
      const auto decl_id = _fast_sta.makeClockScopeHandle(id, clocks.size());
      for (const auto& [identity, source_id] : _timing_contexts.clocks) {
        if (identity.second.empty()) {
          candidate.clocks.emplace(identity, decl_id);
        }
      }
    }
    CTSLOG.info(Loc::current(), "FastSTA synthesis shared clock transaction: physical_scopes=", clocks.size(), ", declaration_scope=", declarations, ".");
    contexts = std::move(candidate);
    return okStatus("CTS clock topology and affected timing prepared.");
  }
  auto remaining = _timing_contexts.uniqueIds().size();
  std::optional<FastStaContextId> logic_source;

  std::unordered_map<FastStaContextId, FastStaContextId> pending_by_source;
  const auto synchronize = [&](FastStaContextId committed, const Clock* owner) -> FastStaBuildResult {
    auto pending = _fast_sta.beginContextTransaction(committed);
    if (!pending.context_id.has_value()) {
      return pending;
    }
    const auto result = _fast_sta.synchronizeClockContextImpl(*pending.context_id,
                                                              {.clock = owner,
                                                               .constraints = &_timing_constraints,
                                                               .require_power = true,
                                                               .committed_design = &design,
                                                               .committed_layout = &clock_layout,
                                                               .propagate_all_clocks = true,
                                                               .defer_logic_timing = owner == nullptr && !design.get_clocks().empty(),
                                                               .use_design_clock_order = multi_clock},
                                                              reusable_routes == nullptr ? std::nullopt : reusable_routes->id(), {}, true, nullptr,
                                                              --remaining == 0U ? reusable_routes : nullptr, logic_source);
    if (!result.context_id.has_value()) {
      (void) _fast_sta.discardContextTransaction(*pending.context_id);
    } else if (multi_clock && owner != nullptr && !logic_source) {
      logic_source = result.context_id;
    }
    return result;
  };
  for (const auto& clock_context : _timing_contexts.clocks) {
    const auto& identity = clock_context.first;
    const auto id = clock_context.second;
    const Clock* owner = nullptr;
    for (const auto* clock : design.get_clocks()) {
      if (identity == std::pair{clock->get_clock_name(), clock->get_clock_net_name()}) {
        owner = clock;
        break;
      }
    }
    // A declaration-scoped context has no owning clock in the design and no net name: it
    // belongs to a virtual clock, or to a declared clock with no materialized tree (a
    // reference clock whose only load is a macro). Both are declaration-scoped by
    // construction, so the empty net name is the property to test, not virtuality.
    if (owner == nullptr && !std::ranges::any_of(_timing_constraints.clocks, [&](const auto& declaration) -> bool {
          return declaration.clock_name == identity.first && identity.second.empty();
        })) {
      releaseTimingContexts(candidate);
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_synthesis_clock_missing:" + identity.first);
    }
    if (const auto found = pending_by_source.find(id); found != pending_by_source.end()) {
      candidate.clocks.emplace(identity, found->second);
      continue;
    }
    Monitor view_monitor;
    const auto result = synchronize(id, owner);
    CTSLOG.info(Loc::current(), "FastSTA synthesis context synchronization: clock=", identity.first, ", wall_s=", view_monitor.getElapsedSeconds(),
                ", cpu_s=", view_monitor.getCPUSeconds(), ", success=", result.ok(), ".");
    if (!result.context_id.has_value()) {
      releaseTimingContexts(candidate);
      return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_synthesis_sync_failed:" + identity.first + ":" + result.failure_reason);
    }
    pending_by_source.emplace(id, *result.context_id);
    candidate.clocks.emplace(identity, *result.context_id);
    if (remaining != 0U)
      (void) Utility::releaseMemory();
  }
  if (_timing_contexts.unclocked.has_value()) {
    const auto result = synchronize(*_timing_contexts.unclocked, nullptr);
    if (!result.context_id.has_value()) {
      releaseTimingContexts(candidate);
      return failureStatus(DataManagerStatusCode::kCommitError, result.failure_reason);
    }
    candidate.unclocked = result.context_id;
  }
  contexts = std::move(candidate);
  return okStatus("CTS clock topology and affected timing prepared.");
}

auto DataManager::TimingContextSet::uniqueIds() const -> std::vector<FastStaContextId>
{
  std::vector<FastStaContextId> ids;
  ids.reserve(clocks.size() + static_cast<std::size_t>(unclocked.has_value()));
  std::unordered_set<FastStaContextId> seen;
  for (const auto& [identity, id] : clocks) {
    if (seen.insert(id).second) {
      ids.push_back(id);
    }
  }
  if (unclocked && seen.insert(*unclocked).second) {
    ids.push_back(*unclocked);
  }
  return ids;
}

auto DataManager::commitPreparedTimingContexts(TimingContextSet& contexts) -> DataManagerStatus
{
  const auto pending_ids = contexts.uniqueIds();
  if (pending_ids.empty()) {
    return okStatus("CTS has no pending timing contexts to commit.");
  }
  if (!_fast_sta.commitContextTransactions(pending_ids)) {
    releaseTimingContexts(contexts);
    CTSLOG.warn(Loc::current(), "FastSTA: validated synthesis transaction commit failed.");
    return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_synthesis_transaction_commit_failed");
  }
  (void) Utility::releaseMemory();
  return okStatus("CTS clock topology and affected timing committed.");
}

auto DataManager::getClockTimingContext(std::string_view clock_name, std::string_view clock_net_name) const -> std::optional<FastStaContextId>
{
  const auto iter = _timing_contexts.clocks.find(std::pair{std::string(clock_name), std::string(clock_net_name)});
  return iter == _timing_contexts.clocks.end() ? std::nullopt : std::optional<FastStaContextId>{iter->second};
}

auto DataManager::buildClockProposalContext(const Design& design, const ClockLayout& clock_layout, std::size_t clock_index,
                                            std::optional<FastStaContextId> prepared_context, bool require_power) -> FastStaBuildResult
{
  const auto clocks = design.get_clocks();
  if ((_state != CTSRunState::kInputReady && _state != CTSRunState::kSynthesisCommitted) || clock_index >= clocks.size() || clocks[clock_index] == nullptr)
    return {.failure_reason = "clock_proposal_input_unavailable"};
  auto source = getClockTimingContext(clocks[clock_index]->get_clock_name(), clocks[clock_index]->get_clock_net_name());
  if (!source)
    return {.failure_reason = "clock_proposal_complete_context_unavailable"};
  return _fast_sta.buildClockProposalContext(*source,
                                             {.clock = clocks[clock_index],
                                              .timing_graph = nullptr,
                                              .constraints = &_timing_constraints,
                                              .require_power = require_power,
                                              .committed_design = &design,
                                              .committed_layout = &clock_layout,
                                              .propagate_all_clocks = true},
                                             prepared_context);
}

auto DataManager::buildClockProposalBatch(const Design& design, const ClockLayout& clock_layout, std::optional<FastStaContextId> prepared_context,
                                          bool require_power, const std::unordered_set<std::string>* dirty_nets) -> FastStaClockProposalBatch
{
  const auto fail_batch = [](std::string reason) -> FastStaClockProposalBatch {
    return FastStaClockProposalBatch{.shared_context_id = std::nullopt, .clock_context_ids = {}, .failure_reason = std::move(reason)};
  };
  const auto& clocks = design.get_clocks();
  if ((_state != CTSRunState::kInputReady && _state != CTSRunState::kSynthesisCommitted) || clocks.empty()) {
    return fail_batch("clock_proposal_input_unavailable");
  }
  std::vector<FastStaContextId> source_ids;
  source_ids.reserve(clocks.size());
  for (const auto* clock : clocks) {
    if (clock == nullptr) {
      return fail_batch("clock_proposal_input_unavailable");
    }
    const auto source = getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
    if (!source.has_value()) {
      return fail_batch("clock_proposal_complete_context_unavailable");
    }
    source_ids.push_back(*source);
  }
  return _fast_sta.buildClockProposalBatch(source_ids, design, clock_layout, _timing_constraints, prepared_context, require_power, dirty_nets);
}

void DataManager::releaseTimingContexts(TimingContextSet& contexts)
{
  for (const auto id : contexts.uniqueIds()) {
    (void) _fast_sta.eraseContext(id);
  }
  contexts = {};
}

auto DataManager::commitSynthesis(std::unique_ptr<Design> design, ClockLayout clock_layout, const SynthesisTraceSummary& summary, bool verify_clock_electrical,
                                  ScopedFastStaContext* reusable_routes, OptimizationSummary* optimization, bool reject_electrical_regression,
                                  ScopedFastStaContext* verified_timing) -> DataManagerStatus
{
  Monitor commit_monitor;
  if (_state != CTSRunState::kInputReady && _state != CTSRunState::kSynthesisCommitted) {
    return failureStatus(DataManagerStatusCode::kInvalidState, "synthesis commit requires input-ready or synthesis-committed state.");
  }
  if (design == nullptr || summary.outcome == SynthesisOutcome::kFailed || (summary.outcome == SynthesisOutcome::kFinished && !summary.success)) {
    return failureStatus(DataManagerStatusCode::kCommitError, "synthesis result is not committable.");
  }
  if (!design->rebuildClockDAG()) {
    return makeClockGraphFailureStatus(DataManagerStatusCode::kCommitError, "synthesis result is not a valid clock DAG", design->get_clock_dag());
  }
  TimingContextSet contexts;
  Monitor timing_monitor;
  auto timing_status = prepareTimingContexts(*design, clock_layout, contexts, reusable_routes, verified_timing);
  const double timing_wall_s = timing_monitor.getElapsedSeconds();
  const double timing_cpu_s = timing_monitor.getCPUSeconds();
  CTSLOG.info(Loc::current(), "FastSTA synthesis commit timing: operation=clock_topology_synchronization, wall_s=", timing_wall_s, ", cpu_s=", timing_cpu_s,
              ", success=", timing_status.ok(), ".");
  if (!timing_status.ok()) {
    return timing_status;
  }
  std::vector<ClockElectricalViolations> committed_violations;
  ClockElectricalViolations total_violations;
  if (verify_clock_electrical) {
    const auto clocks = design->get_clocks();
    committed_violations.reserve(clocks.size());
    for (std::size_t index = 0U; index < clocks.size(); ++index) {
      const auto* clock = clocks[index];
      const auto& clock_name = clock->get_clock_name();
      const auto id = contexts.clocks.at({clock_name, clock->get_clock_net_name()});
      const auto scope = _fast_sta.queryClockElectricalScope(id);
      const auto electrical_failure = [&] {
        releaseTimingContexts(contexts);
        return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_synthesis_electrical_failed:" + clock_name);
      };
      if (!scope) {
        return electrical_failure();
      }
      ClockElectricalViolations violations;
      const auto report_violation = [&](std::string_view kind, const std::string& net, const std::string& pin, double measured, double limit) {
        CTSLOG.error(Loc::current(), Logger::NonFatal{}, "ERROR: Synthesis commit candidate DRV: clock=", clock_name, ", kind=", kind, ", net=", net,
                     ", pin=", pin, std::setprecision(std::numeric_limits<double>::max_digits10), ", measured_val=", measured, ", limit_val=", limit);
      };
      for (const auto net_id : scope->net_ids) {
        const auto cap = _fast_sta.queryCapStatus(id, net_id);
        const auto fanout = _fast_sta.queryFanoutStatus(id, net_id);
        if (!cap || !fanout) {
          return electrical_failure();
        }
        if (cap->violated || fanout->violated) {
          const auto* net = design->findNet(cap->net_name);
          const auto* driver = net == nullptr ? nullptr : net->get_driver();
          const auto pin = driver == nullptr ? std::string{"<unknown>"} : Design::getPinFullName(driver);
          if (cap->violated) {
            ++violations.cap;
            report_violation("cap", cap->net_name, pin, cap->load_cap_pf, cap->max_cap_pf);
          }
          if (fanout->violated) {
            ++violations.fanout;
            report_violation("fanout", fanout->net_name, pin, static_cast<double>(fanout->fanout), fanout->max_fanout);
          }
        }
      }
      const auto slew_limits = _fast_sta.collectClockSlewLimits(id, scope->node_ids);
      if (!slew_limits) {
        return electrical_failure();
      }
      for (std::size_t i = 0U; i < scope->node_ids.size(); ++i) {
        if (!(*slew_limits)[i].violated) {
          continue;
        }
        const auto slew = _fast_sta.querySlewStatus(id, scope->node_ids[i]);
        if (!slew) {
          return electrical_failure();
        }
        ++violations.slew;
        const auto* pin = design->findPin(slew->node_name);
        const auto* net = pin == nullptr ? nullptr : pin->get_net();
        report_violation("slew", net == nullptr ? "<unknown>" : net->get_name(), slew->node_name, slew->slew_ns, slew->max_slew_ns);
      }
      if (optimization == nullptr) {
        if (violations.total() != 0U) {
          return electrical_failure();
        }
      } else {
        if (index >= optimization->clock_timing.size() || optimization->clock_timing[index].clock != clock_name) {
          return electrical_failure();
        }
        const auto& before = optimization->clock_timing[index].electrical_violations;
        if (reject_electrical_regression && violations.total() > before.total()) {
          return electrical_failure();
        }
      }
      committed_violations.push_back(violations);
      total_violations.cap += violations.cap;
      total_violations.slew += violations.slew;
      total_violations.fanout += violations.fanout;
    }
  }
  auto commit_status = commitPreparedTimingContexts(contexts);
  if (!commit_status.ok()) {
    return commit_status;
  }
  if (verify_clock_electrical && optimization != nullptr) {
    optimization->committed_electrical_violations = total_violations;
    for (std::size_t index = 0U; index < committed_violations.size(); ++index) {
      auto& clock = optimization->clock_timing[index];
      clock.committed_electrical_violations = committed_violations[index];
      const auto& drv = committed_violations[index];
      CTSLOG.info(Loc::current(), "Committed clock electrical: clock=", clock.clock, ", DRVs=", drv.cap, "/", drv.slew, "/", drv.fanout);
    }
    if (total_violations.total() != 0U) {
      optimization->status = "optimized_with_residual_drv";
      if (optimization->electrical_violations.total() == 0U) {
        optimization->reason = "residual_drv=" + std::to_string(total_violations.cap) + "/" + std::to_string(total_violations.slew) + "/"
                               + std::to_string(total_violations.fanout);
      }
      CTSLOG.error(Loc::current(), Logger::NonFatal{}, "ERROR: Committed clock DRVs: cap/slew/fanout=", total_violations.cap, "/", total_violations.slew, "/",
                   total_violations.fanout, ", continuing CTS instantiation and export");
    }
  }
  replaceCommittedDesign(std::move(design), std::move(clock_layout), std::move(contexts));
  _synthesis_summary = summary;
  _state = CTSRunState::kSynthesisCommitted;
  CTSLOG.info(Loc::current(), "CTS synthesis commit: wall_s=", commit_monitor.getElapsedSeconds(), ", cpu_s=", commit_monitor.getCPUSeconds(), ".");
  return okStatus("CTS synthesis result committed.");
}

auto DataManager::commitInstantiation(const InstantiationSummary& summary) -> DataManagerStatus
{
  if (_state != CTSRunState::kSynthesisCommitted) {
    return failureStatus(DataManagerStatusCode::kInvalidState, "instantiation commit requires synthesized state.");
  }
  if (!summary.success) {
    return failureStatus(DataManagerStatusCode::kCommitError, "instantiation result is not committable.");
  }
  _instantiation_summary = summary;
  _clock_layout.markInstantiationDone(true);
  _state = CTSRunState::kInstantiationCommitted;
  return okStatus("CTS instantiation result committed.");
}

auto DataManager::commitEvaluation(EvaluationState state) -> DataManagerStatus
{
  if (_state != CTSRunState::kInstantiationCommitted) {
    return failureStatus(DataManagerStatusCode::kInvalidState, "evaluation commit requires instantiated state.");
  }
  if (!state.summary.has_evaluation_result) {
    return failureStatus(DataManagerStatusCode::kCommitError, "evaluation result is unavailable.");
  }
  _evaluation_state = std::move(state);
  _state = CTSRunState::kEvaluationCommitted;
  return okStatus("CTS evaluation result committed.");
}

auto DataManager::hasCommittedEvaluation() const -> bool
{
  return _state == CTSRunState::kEvaluationCommitted && _evaluation_state.summary.has_evaluation_result && _evaluation_state.statistics.valid;
}

auto DataManager::getCommittedEvaluationState() const -> const EvaluationState*
{
  return hasCommittedEvaluation() ? &_evaluation_state : nullptr;
}

void DataManager::replaceCommittedDesign(std::unique_ptr<Design> design, ClockLayout clock_layout, TimingContextSet contexts)
{
  releaseTimingContexts(_timing_contexts);
  _wrapper.clearCtsBindings();
  _design = std::move(design);
  _clock_layout = std::move(clock_layout);
  _timing_contexts = std::move(contexts);
}

void DataManager::reset()
{
  _evaluation_state = EvaluationState{};
  _instantiation_summary = InstantiationSummary{};
  _optimization_summary = OptimizationSummary{};
  _synthesis_summary = SynthesisTraceSummary{};
  _clock_layout.reset();
  releaseTimingContexts(_timing_contexts);
  _fast_sta.reset();
  _timing_constraints = {};
  _wrapper.reset();
  _design = std::make_unique<Design>();
  _config.reset();
  _state = CTSRunState::kEmpty;
}

}  // namespace icts
