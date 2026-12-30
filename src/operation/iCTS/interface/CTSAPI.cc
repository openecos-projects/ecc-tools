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
 * @file CTSAPI.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-01-07
 * @brief iCTS API implementation.
 */
#include "CTSAPI.hh"

#include <cmath>
#include <exception>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ClockLeafTiming.hh"
#include "Design.hh"
#include "FastSTA.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "ReplayCapture.h"
#include "Utility.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/Inst.hh"
#include "evaluation/Evaluation.hh"
#include "instantiation/Instantiation.hh"
#include "output/Output.hh"
#include "routing/Router.hh"
#include "summary/StageSummary.hh"
#include "synthesis/Synthesis.hh"
#include "synthesis/optimization/ClockTreeModel.hh"

namespace icts {
namespace {

// The completion line rounds to whole seconds. Runtime comparison needs the
// CTS flow's CPU time at the resolution getrusage provides.
void logFlowRuntime(const Monitor& monitor)
{
  CTSLOG.info(Loc::current(), "CTS flow runtime: elapsed_s=", monitor.getElapsedSeconds(), ", cpu_s=", monitor.getCPUSeconds());
}

auto buildCTSSummary(const QorSummary& qor_summary) -> CTSSummary
{
  CTSSummary summary{};
  summary.buffer_num = qor_summary.final_clock_buffer_count;
  summary.buffer_area = qor_summary.final_buffer_area_um2;
  summary.clock_path_min_buffer = qor_summary.clock_path_min_buffer;
  summary.clock_path_max_buffer = qor_summary.clock_path_max_buffer;
  summary.max_level_of_clock_tree = qor_summary.max_clock_network_level;
  summary.max_clock_wirelength = qor_summary.max_clock_net_wirelength_dbu;
  summary.total_clock_wirelength = qor_summary.total_clock_network_wirelength_dbu;
  return summary;
}

auto buildOkStatus(std::string message, std::vector<std::string> diagnostics = {}) -> CTSStatus
{
  return CTSStatus{.code = CTSStatusCode::kOk, .machine_code = "ok", .message = std::move(message), .diagnostics = std::move(diagnostics)};
}

auto buildInputStatus(const DataManagerStatus& input_status) -> CTSStatus
{
  if (input_status.ok()) {
    if (input_status.message.find("no physical clock targets") != std::string::npos) {
      return CTSStatus{.code = CTSStatusCode::kNoOp,
                       .machine_code = input_status.message,
                       .message = input_status.human_message.empty() ? input_status.message : input_status.human_message,
                       .diagnostics = input_status.diagnostics};
    }
    return buildOkStatus(input_status.message, input_status.diagnostics);
  }
  return CTSStatus{.code = CTSStatusCode::kConfigError,
                   .machine_code = input_status.message,
                   .message = input_status.human_message.empty() ? input_status.message : input_status.human_message,
                   .diagnostics = input_status.diagnostics};
}

// Name the condition that stopped synthesis, so a caller that only sees the returned
// status still learns why no clock tree was produced.
auto describeSynthesisFailure(const SynthesisTraceSummary& synthesis) -> std::string
{
  std::string reason = synthesis.failure_reason.empty() ? synthesis.no_op_reason : synthesis.failure_reason;
  if (reason.empty()) {
    reason = "unspecified";
  }
  reason += " (clocks " + std::to_string(synthesis.successful_clocks) + "/" + std::to_string(synthesis.total_clocks) + " built";
  if (synthesis.skipped_clocks > 0U) {
    reason += ", " + std::to_string(synthesis.skipped_clocks) + " skipped";
  }
  if (synthesis.failed_clocks > 0U) {
    reason += ", " + std::to_string(synthesis.failed_clocks) + " failed";
  }
  reason += ")";
  return reason;
}

}  // namespace

CTSAPI::CTSAPI() = default;

CTSAPI::~CTSAPI() = default;

auto CTSAPI::setDesignSource(std::shared_ptr<CtsDesignSource> source) -> void
{
  _design_source = std::move(source);
}

auto CTSAPI::setLastStatus(CTSStatus status) -> CTSStatus
{
  const std::lock_guard lock(_status_mutex);
  _last_status = status;
  return status;
}

auto CTSAPI::setLifecycleStatus(CTSStatus status) -> CTSStatus
{
  auto snapshot = CTSStatusSnapshot{.status = status, .init_diagnostics = status.diagnostics};
  const std::lock_guard lock(_status_mutex);
  _last_status = std::move(snapshot.status);
  _init_diagnostics = std::move(snapshot.init_diagnostics);
  return status;
}

auto CTSAPI::runCTS(const std::string& config_file, const std::string& work_dir) -> CTSStatus
{
  auto init_status = init(config_file, work_dir);
  if (!init_status.ok()) {
    return init_status;
  }
  return runCTS();
}

auto CTSAPI::runCTS() -> CTSStatus
{
  auto& api = getInst();
  if (!api._initialized) {
    return api.setLastStatus(
        CTSStatus{.code = CTSStatusCode::kNotInitialized, .machine_code = "not_initialized", .message = "CTS is not initialized.", .diagnostics = {}});
  }

  Monitor monitor;
  try {
    CTSLOG.info(Loc::current(), "Starting CTS flow...");
    ecc::replay::guarded([&] { ecc::replay::sample("cts_start", "run CTS", nlohmann::json::object(), "patch", "analysis_state"); });
    const auto synthesis
        = ecc::replay::enabled() ? Synthesis::run([] { ecc::replay::analysisPhase("synthesis_complete", "run CTS"); }, true) : Synthesis::run();
    if (synthesis.outcome == SynthesisOutcome::kNoOp) {
      logFlowRuntime(monitor);
      CTSLOG.info(Loc::current(), "Completed CTS flow with no work", monitor.getStatsInfo());
      return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kNoOp,
                                         .machine_code = synthesis.no_op_reason.empty() ? "no_op" : synthesis.no_op_reason,
                                         .message = synthesis.no_op_reason,
                                         .diagnostics = {}});
    }
    if (!synthesis.success || synthesis.outcome != SynthesisOutcome::kFinished) {
      logFlowRuntime(monitor);
      const auto reason = describeSynthesisFailure(synthesis);
      CTSLOG.warn(Loc::current(), "CTS flow failed during synthesis: ", reason, monitor.getStatsInfo());
      return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError,
                                         .machine_code = synthesis.failure_reason.empty() ? "synthesis_failed" : synthesis.failure_reason,
                                         .message = "CTS synthesis failed: " + reason,
                                         .diagnostics = {}});
    }

    // Unified synthesis completes its local optimization before publication.
    const auto& optimization = CTSDM.getOptimizationSummary();
    if (!optimization.success) {
      const auto reason = optimization.reason.empty() ? std::string{"unspecified"} : optimization.reason;
      CTSLOG.warn(Loc::current(), "CTS flow failed during optimization: ", reason, monitor.getStatsInfo());
      return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError,
                                         .machine_code = optimization.reason.empty() ? "optimization_failed" : optimization.reason,
                                         .message = "CTS optimization failed: " + reason,
                                         .diagnostics = {}});
    }
    ecc::replay::guarded([&] {
      ecc::replay::sample(
          "optimization_complete", "run CTS", nlohmann::json::object(), "patch", "analysis_state",
          {{"accepted_sizing_edits", optimization.accepted_sizing_edit_count.value_or(0U)}, {"accepted_physical_edits", optimization.accepted_edit_count}});
    });
    Monitor instantiation_monitor;
    const auto instantiation = Instantiation::run();
    CTSLOG.info(Loc::current(), "CTS instantiation: wall_s=", instantiation_monitor.getElapsedSeconds(), ", cpu_s=", instantiation_monitor.getCPUSeconds());
    if (!instantiation.success) {
      CTSLOG.warn(Loc::current(), "CTS flow failed during instantiation: ", instantiation.failure_reason, monitor.getStatsInfo());
      return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError,
                                         .machine_code = instantiation.failure_reason.empty() ? "instantiation_failed" : instantiation.failure_reason,
                                         .message = "CTS instantiation failed: " + instantiation.failure_reason,
                                         .diagnostics = {}});
    }
    Monitor evaluation_monitor;
    const auto evaluation = Evaluation::run();
    CTSLOG.info(Loc::current(), "CTS evaluation: wall_s=", evaluation_monitor.getElapsedSeconds(), ", cpu_s=", evaluation_monitor.getCPUSeconds());
    if (!evaluation.summary.evaluation_ready) {
      CTSLOG.warn(Loc::current(), "CTS flow failed during evaluation", monitor.getStatsInfo());
      return api.setLastStatus(
          CTSStatus{.code = CTSStatusCode::kFlowError, .machine_code = "evaluation_not_ready", .message = "CTS evaluation failed.", .diagnostics = {}});
    }

    const auto& qor = CTSDM.getEvaluationState().summary;
    const auto committed_drv = optimization.committed_electrical_violations.value_or(optimization.electrical_violations);
    LogTableRows key_results{{"Final Clock Buffers", ToLogTableCell(qor.final_clock_buffer_count)},
                             {"Final Buffer Area (um^2)", qor.final_buffer_area_um2.has_value() ? ToLogTableCell(*qor.final_buffer_area_um2) : "unavailable"},
                             {"Accepted Physical Edits", ToLogTableCell(optimization.accepted_edit_count)},
                             {"Committed Clock Electrical Legal", committed_drv.total() == 0U ? "yes" : "no"},
                             {"Committed Clock Cap DRVs", ToLogTableCell(committed_drv.cap)},
                             {"Committed Clock Slew DRVs", ToLogTableCell(committed_drv.slew)},
                             {"Committed Clock Fanout DRVs", ToLogTableCell(committed_drv.fanout)},
                             {"Materialized Route DRVs", ToLogTableCell(optimization.electrical_violations.routed)},
                             {"Maximum Clock Net Wirelength (um)", ToLogTableCell(qor.max_clock_net_wirelength_um)},
                             {"Total Clock Network Wirelength (um)", ToLogTableCell(qor.total_clock_network_wirelength_um)},
                             {"Path Buffer Minimum", ToLogTableCell(qor.clock_path_min_buffer)},
                             {"Path Buffer Maximum", ToLogTableCell(qor.clock_path_max_buffer)},
                             {"Maximum Clock Level", ToLogTableCell(qor.max_clock_network_level)}};
    if (optimization.accepted_sizing_edit_count.has_value()) {
      key_results.push_back({"Accepted Sizing Edits", ToLogTableCell(*optimization.accepted_sizing_edit_count)});
    }
    EmitLogTable(Loc::current(), "CTS Key Results", {"Metric", "Value"}, key_results);
    logFlowRuntime(monitor);
    CTSLOG.info(Loc::current(), "Completed CTS flow", monitor.getStatsInfo());
    return api.setLastStatus(buildOkStatus("CTS flow finished."));
  } catch (const CtsError& ex) {
    if (DataManager::hasInst() && CTSDM.getState() >= CTSRunState::kSynthesisCommitted) {
      CTSDM.markFailed();
    }
    CTSLOG.warn(Loc::current(), "CTS flow failed: ", ex.what());
    return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError, .machine_code = "exception", .message = ex.what(), .diagnostics = {}});
  } catch (const std::exception& ex) {
    if (DataManager::hasInst() && CTSDM.getState() >= CTSRunState::kSynthesisCommitted) {
      CTSDM.markFailed();
    }
    CTSLOG.warn(Loc::current(), "CTS flow threw an exception: ", ex.what());
    return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError, .machine_code = "exception", .message = ex.what(), .diagnostics = {}});
  }
}

auto CTSAPI::report(const std::string& save_dir) -> CTSStatus
{
  auto& api = getInst();
  if (!api._initialized) {
    return api.setLastStatus(
        CTSStatus{.code = CTSStatusCode::kNotInitialized, .machine_code = "not_initialized", .message = "CTS is not initialized.", .diagnostics = {}});
  }
  try {
    const auto report = Output::run(save_dir);
    return api.setLastStatus(report.success ? buildOkStatus("CTS reports emitted.")
                                            : CTSStatus{.code = CTSStatusCode::kReportError,
                                                        .machine_code = "report_generation_failed",
                                                        .message = "CTS report generation failed.",
                                                        .diagnostics = {}});
  } catch (const CtsError& ex) {
    CTSLOG.warn(Loc::current(), "CTS report failed: ", ex.what());
    return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kReportError, .machine_code = "exception", .message = ex.what(), .diagnostics = {}});
  } catch (const std::exception& ex) {
    CTSLOG.warn(Loc::current(), "CTS report threw an exception: ", ex.what());
    return api.setLastStatus(CTSStatus{.code = CTSStatusCode::kReportError, .machine_code = "exception", .message = ex.what(), .diagnostics = {}});
  }
}

auto CTSAPI::destroyCTS() -> CTSStatus
{
  auto& api = getInst();
  Logger::initInst();
  CTSLOG.info(Loc::current(), "Starting CTS destruction...");
  DataManager::destroyInst();
  Router::clearClockRouteObstructions();
  api._design_source.reset();
  api._initialized = false;
  const auto memory_stats = Utility::releaseMemory();
  const auto status = api.setLifecycleStatus(buildOkStatus("CTS destruction completed."));
  if (memory_stats.supported) {
    CTSLOG.info(Loc::current(), "Completed CTS destruction; allocator release supported, RSS before=", Utility::formatFixed(memory_stats.rss_before_mb, 2),
                " MiB, RSS after=", Utility::formatFixed(memory_stats.rss_after_mb, 2), " MiB.");
  } else {
    CTSLOG.info(Loc::current(), "Completed CTS destruction; allocator release unsupported.");
  }
  Logger::destroyInst();
  return status;
}

auto CTSAPI::abortCTS() -> CTSStatus
{
  (void) destroyCTS();
  auto& api = getInst();
  return api.setLastStatus(buildOkStatus("CTS aborted and input source released."));
}

auto CTSAPI::init(const std::string& config_file, const std::string& work_dir) -> CTSStatus
{
  auto& api = getInst();
  auto design_source = std::move(api._design_source);
  (void) destroyCTS();
  api._design_source = std::move(design_source);
  Logger::initInst();
  Monitor monitor;
  const auto handle_exception = [&](const char* message) {
    auto status = CTSStatus{.code = CTSStatusCode::kConfigError, .machine_code = "configuration_error", .message = message, .diagnostics = {}};
    if (DataManager::hasInst()) {
      status.diagnostics = CTSDM.getConfig().get_warnings();
    }
    (void) destroyCTS();
    return api.setLifecycleStatus(std::move(status));
  };
  try {
    CTSLOG.info(Loc::current(), "Starting CTS initialization...");
    DataManager::initInst();
    CTSDM.setDesignSource(api._design_source);
    const auto input_status = CTSDM.input(DataManagerInput{
        .config_file = config_file,
        .work_dir = work_dir,
    });
    auto status = buildInputStatus(input_status);
    if (!input_status.ok()) {
      CTSLOG.warn(Loc::current(), "CTS initialization failed: ", input_status.message, monitor.getStatsInfo());
      (void) destroyCTS();
    } else {
      api._initialized = true;
      CTSLOG.info(Loc::current(), "Completed CTS initialization", monitor.getStatsInfo());
      CTSLOG.printLogFilePath();
    }
    return api.setLifecycleStatus(std::move(status));
  } catch (const CtsError& ex) {
    CTSLOG.warn(Loc::current(), "CTS initialization failed: ", ex.what());
    return handle_exception(ex.what());
  } catch (const std::exception& ex) {
    CTSLOG.warn(Loc::current(), "CTS initialization threw an exception: ", ex.what());
    return handle_exception(ex.what());
  }
}

auto CTSAPI::lastStatus() -> CTSStatus
{
  const auto& api = getInst();
  const std::lock_guard lock(api._status_mutex);
  return api._last_status;
}

auto CTSAPI::lastStatusSnapshot() -> CTSStatusSnapshot
{
  const auto& api = getInst();
  const std::lock_guard lock(api._status_mutex);
  return {.status = api._last_status, .init_diagnostics = api._init_diagnostics};
}

auto CTSAPI::initDiagnostics() -> std::vector<std::string>
{
  const auto& api = getInst();
  const std::lock_guard lock(api._status_mutex);
  return api._init_diagnostics;
}

auto CTSAPI::outputSummaryResult() -> CTSSummaryResult
{
  auto& api = getInst();
  if (!api._initialized) {
    return {};
  }
  const auto fail = [&api](std::string message) -> CTSSummaryResult {
    CTSLOG.warn(Loc::current(), "CTS outputSummary failed: ", message);
    return {
        .status
        = api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError, .machine_code = "output_failed", .message = std::move(message), .diagnostics = {}}),
        .summary = {},
    };
  };
  try {
    return {.status = {}, .summary = buildCTSSummary(CTSDM.getEvaluationState().summary)};
  } catch (const std::exception& ex) {
    return fail(ex.what());
  } catch (...) {
    return fail("Unknown exception while exporting the CTS summary.");
  }
}

auto CTSAPI::outputSummary() -> QorSummary
{
  return getInst()._initialized ? CTSDM.getEvaluationState().summary : QorSummary{};
}

auto CTSAPI::outputClockTiming() -> std::vector<CTSTimingClock>
{
  auto result = outputClockTimingResult();
  if (!result.status.ok()) {
    throw std::runtime_error(result.status.message);
  }
  return std::move(result.clocks);
}

auto CTSAPI::outputClockTimingResult() -> CTSClockTimingResult
{
  auto& api = getInst();
  if (!api._initialized) {
    return {};
  }
  const auto fail = [&api](std::string message) -> CTSClockTimingResult {
    CTSLOG.warn(Loc::current(), "CTS outputClockTiming failed: ", message);
    return {
        .status
        = api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError, .machine_code = "output_failed", .message = std::move(message), .diagnostics = {}}),
        .clocks = {},
    };
  };
  try {
    CTSClockTimingResult result;
    const auto clocks = CTSDM.getDesign().get_clocks();
    for (const auto& timing : CTSDM.getOptimizationSummary().clock_timing) {
      // ClockOptimizer builds the summary in design owner order. A name
      // alone is ambiguous for clocks sharing a group name.
      const auto index = result.clocks.size();
      if (index >= clocks.size() || !clocks[index] || timing.clock != clocks[index]->get_clock_name()) {
        return fail("Missing CTS timing owner for clock " + timing.clock);
      }
      const auto& clock = *clocks[index];
      const auto context = CTSDM.getClockTimingContext(timing.clock, clock.get_clock_net_name());
      const auto view = context ? CTSDM.getFastSTA().clockTimingView(*context) : std::nullopt;
      if (!view) {
        return fail("Missing CTS timing context for clock " + timing.clock);
      }
      const auto leaves = measureLeafTiming(*view, clock);
      if (leaves.sink_count != timing.sink_count) {
        return fail("Inconsistent CTS sink timing for clock " + timing.clock);
      }
      result.clocks.push_back(CTSTimingClock{
          .clock = timing.clock,
          .sink_count = timing.sink_count,
          .target_skew_ns = timing.target_skew_ns,
          .initial_skew_ns = timing.initial_skew_ns,
          .optimized_skew_ns = timing.optimized_skew_ns,
          .min_insertion_latency_ns = timing.min_insertion_latency_ns,
          .max_insertion_latency_ns = timing.max_insertion_latency_ns,
          .mean_insertion_latency_ns = timing.mean_insertion_latency_ns,
          .target_met = timing.target_met,
          .leaf_sink_count = leaves.count,
          .gate_input_count = leaves.gate_count,
          .leaf_skew_ns = leaves.skew(),
          .leaf_target_met = leaves.count > 0 && leaves.skew() <= timing.target_skew_ns + optimization::kTimingEpsilonNs,
      });
    }
    return result;
  } catch (const std::exception& ex) {
    return fail(ex.what());
  } catch (...) {
    return fail("Unknown exception while exporting CTS clock timing.");
  }
}

namespace {

auto clockPointKindName(FastStaClockPointKind kind) -> std::string
{
  switch (kind) {
    case FastStaClockPointKind::kSource:
      return "source";
    case FastStaClockPointKind::kBufferInput:
      return "buffer_input";
    case FastStaClockPointKind::kBufferOutput:
      return "buffer_output";
    case FastStaClockPointKind::kSink:
      return "sink";
  }
  return "sink";
}

auto clockCellRoleName(ClockPropagationKind kind) -> std::string
{
  switch (kind) {
    case ClockPropagationKind::kBuffer:
      return "buffer";
    case ClockPropagationKind::kInverter:
      return "inverter";
    case ClockPropagationKind::kClockGate:
      return "clock_gate";
    case ClockPropagationKind::kIoPad:
      return "io_pad";
    case ClockPropagationKind::kClockMux:
      return "clock_mux";
  }
  return "buffer";
}

auto clockTransitionName(FastStaClockGraphTransition transition) -> std::string
{
  return transition == FastStaClockGraphTransition::kRise ? "rise" : "fall";
}

auto clockAnalysisName(FastStaClockGraphAnalysis analysis) -> std::string
{
  return analysis == FastStaClockGraphAnalysis::kEarly ? "early" : "late";
}

auto buildClockNetwork(const Clock& clock, const FastStaClockGraph& graph) -> CTSClockNetwork
{
  std::unordered_map<std::string, std::string> role_by_instance;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.inst != nullptr) {
      role_by_instance.emplace(arc.inst->get_name(), clockCellRoleName(arc.kind));
    }
  }
  CTSClockNetwork network{.name = clock.get_clock_name(),
                          .net_name = clock.get_clock_net_name(),
                          .roots = graph.root_node_ids,
                          .timing_available = graph.timing_available,
                          .diagnostic = graph.diagnostic};
  network.nodes.reserve(graph.nodes.size());
  for (const auto& source : graph.nodes) {
    CTSClockGraphNode node{.id = source.id,
                           .name = source.name,
                           .instance_name = source.instance_name,
                           .pin_name = source.pin_name,
                           .master = source.cell_master,
                           .kind = clockPointKindName(source.kind),
                           .x_dbu = source.location.x_dbu,
                           .y_dbu = source.location.y_dbu,
                           .position_valid = source.position_valid,
                           .sink = source.sink,
                           .inactive = source.inactive,
                           .arrival_valid = source.arrival_ns.has_value(),
                           .slew_valid = source.slew_ns.has_value(),
                           .arrival_ns = source.arrival_ns.value_or(0.0),
                           .slew_ns = source.slew_ns.value_or(0.0)};
    const auto role = role_by_instance.find(source.instance_name);
    if (role != role_by_instance.end()) {
      node.cell_role = role->second;
    } else if (source.kind == FastStaClockPointKind::kSource) {
      node.cell_role = "source";
    } else if (source.kind == FastStaClockPointKind::kSink) {
      node.cell_role = "sink";
    } else {
      node.cell_role = "buffer";
    }
    node.timing_states.reserve(source.timing_states.size());
    for (const auto& state : source.timing_states) {
      node.timing_states.push_back(CTSClockGraphTimingState{.analysis = clockAnalysisName(state.analysis),
                                                            .source_edge = clockTransitionName(state.source_transition),
                                                            .local_edge = clockTransitionName(state.local_transition),
                                                            .predecessor = state.predecessor_node_id,
                                                            .arrival_ns = state.arrival_ns,
                                                            .slew_ns = state.slew_ns,
                                                            .arrival_valid = std::isfinite(state.arrival_ns),
                                                            .slew_valid = std::isfinite(state.slew_ns)});
    }
    network.nodes.push_back(std::move(node));
  }
  network.edges.reserve(graph.edges.size());
  for (const auto& source : graph.edges) {
    network.edges.push_back(CTSClockGraphEdge{.from = source.from_node_id,
                                              .to = source.to_node_id,
                                              .cell_arc = source.cell_arc,
                                              .negative_unate = source.negative_unate,
                                              .net_name = source.net_name,
                                              .cell_master = source.cell_master});
  }
  return network;
}

}  // namespace

auto CTSAPI::outputClockGraph() -> CTSClockGraphResult
{
  auto& api = getInst();
  if (!api._initialized) {
    return {
        .status = api.setLastStatus(CTSStatus{.code = CTSStatusCode::kNotInitialized,
                                              .machine_code = "not_initialized",
                                              .message = "CTS must be initialized before exporting the clock graph.",
                                              .diagnostics = {}}),
        .graph = {},
    };
  }
  const auto fail = [&api](std::string message) -> CTSClockGraphResult {
    CTSLOG.warn(Loc::current(), "CTS outputClockGraph failed: ", message);
    return {
        .status
        = api.setLastStatus(CTSStatus{.code = CTSStatusCode::kFlowError, .machine_code = "output_failed", .message = std::move(message), .diagnostics = {}}),
        .graph = {},
    };
  };
  try {
    const auto& design = CTSDM.getDesign();
    if (design.hasNullClock()) {
      return fail("CTS design contains a null clock.");
    }
    CTSClockGraph result;
    for (const auto* clock : design.get_clocks()) {
      const auto context = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
      if (!context.has_value()) {
        return fail("Missing timing context for CTS clock '" + clock->get_clock_name() + "' on net '" + clock->get_clock_net_name() + "'.");
      }
      const auto graph = CTSDM.getFastSTA().collectClockGraph(*context);
      if (!graph.has_value()) {
        return fail("Unable to collect the graph for CTS clock '" + clock->get_clock_name() + "' on net '" + clock->get_clock_net_name() + "'.");
      }

      result.clocks.push_back(buildClockNetwork(*clock, *graph));
    }
    return {.status = buildOkStatus("CTS clock graph exported."), .graph = std::move(result)};
  } catch (const CtsError& ex) {
    return fail(ex.what());
  } catch (const std::exception& ex) {
    return fail(ex.what());
  } catch (...) {
    return fail("An unknown exception occurred while exporting the CTS clock graph.");
  }
}

}  // namespace icts
