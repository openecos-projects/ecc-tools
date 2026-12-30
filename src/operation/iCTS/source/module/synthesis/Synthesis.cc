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
 * @file Synthesis.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-30
 * @brief CTS synthesis entry facade implementation.
 */

#include "synthesis/Synthesis.hh"

#include <omp.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockDAG.hh"
#include "FastSTA.hh"
#include "FastSTALiberty.hh"
#include "InstEditAuthorityReport.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "routing/Router.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/clustering/ClockTreeBuilder.hh"
#include "synthesis/conditioning/BoundaryRegionSynthesis.hh"
#include "synthesis/conditioning/ClockConditioner.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/conditioning/SinkClassifier.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/optimization/ClockOptimizer.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "synthesis/realization/ClockNetlistOps.hh"
#include "synthesis/realization/ClockTopology.hh"
#include "synthesis/realization/SynthesisStatus.hh"
#include "utility/Utility.hh"
#include "wire/ClockWireTechnology.hh"
namespace icts {
class FastSTA;
}
namespace icts {
namespace {
struct ClockSynthesisSummary
{
  bool success = false;
  bool skipped = false;
};
struct ClockSynthesisCounters
{
  std::size_t total_sink_domains = 0U;
  std::size_t hard_macro_sinks = 0U;
  std::size_t regular_sinks = 0U;
};
struct SynthesizedObjectCounts
{
  std::size_t insts = 0U;
  std::size_t nets = 0U;
};
auto CountSynthesizedObjects(const Design& design) -> SynthesizedObjectCounts
{
  SynthesizedObjectCounts counts;
  for (const auto* clock : design.get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    std::unordered_set<const Pin*> synthesized_outputs;
    for (const auto& arc : clock->get_propagation_arcs()) {
      if (arc.origin != ClockPropagationOrigin::kSynthesized) {
        continue;
      }
      ++counts.insts;
      if (arc.output_pin != nullptr) {
        synthesized_outputs.insert(arc.output_pin);
      }
    }
    for (const auto* net : clock->get_nets()) {
      if (net != nullptr && synthesized_outputs.contains(net->get_driver())) {
        ++counts.nets;
      }
    }
  }
  return counts;
}
struct ClockSynthesisRunInput
{
  const Config* config = nullptr;
  Design* design = nullptr;
  ClockPlacementCache* placement_cache = nullptr;
  ClockGateResizeBaseline* baseline = nullptr;
  Wrapper* wrapper = nullptr;
  FastSTA* fast_sta = nullptr;
  std::optional<std::size_t> clock_timing_context;
  Clock* clock = nullptr;
  const Clock* timing_owner = nullptr;
  std::size_t clock_index = 0U;
  ClockLayout* clock_layout = nullptr;
  bool boundary_region = false;
  bool concise = false;
  SynthesisTraceSummary* summary = nullptr;
  ClockSynthesisCounters* counters = nullptr;
};
// Partition valid frontier sinks by their driving net, ordered deterministically by net
// name while keeping per-net sink order stable. Any missing net or driver fails explicitly.
auto GroupFrontierSinksByNet(const std::vector<Pin*>& sinks) -> std::optional<std::vector<std::vector<Pin*>>>
{
  struct NetGroup
  {
    Net* net = nullptr;
    std::vector<Pin*> pins;
  };
  std::vector<NetGroup> groups;
  std::unordered_map<const Net*, std::size_t> group_index_by_net;
  for (auto* sink : sinks) {
    auto* net = sink == nullptr ? nullptr : sink->get_net();
    if (net == nullptr || net->get_driver() == nullptr) {
      return std::nullopt;
    }
    const auto [iter, inserted] = group_index_by_net.emplace(net, groups.size());
    if (inserted) {
      groups.push_back(NetGroup{.net = net, .pins = {}});
    }
    groups[iter->second].pins.push_back(sink);
  }
  std::ranges::stable_sort(groups, {}, [](const NetGroup& group) -> std::string_view { return group.net->get_name(); });
  std::vector<std::vector<Pin*>> result;
  result.reserve(groups.size());
  for (auto& group : groups) {
    result.push_back(std::move(group.pins));
  }
  return result;
}
auto synthesisOutcomeName(SynthesisOutcome outcome) -> const char*
{
  switch (outcome) {
    case SynthesisOutcome::kFinished:
      return "finished";
    case SynthesisOutcome::kFailed:
      return "failed";
    case SynthesisOutcome::kNoOp:
      return "no_op";
  }
  return "unknown";
}
auto RequireSynthesisSummary(SynthesisTraceSummary* summary) -> SynthesisTraceSummary&
{
  if (summary == nullptr) {
    CTSLOG.error(Loc::current(), "Synthesis: trace summary is null.");
  }
  return *summary;
}
struct BoundaryRegion;
class ClockSynthesisRun
{
 public:
  ClockSynthesisRun(const ClockSynthesisRunInput& input, clustering::ClockTreeBuilder& clock_tree_builder)
      : _config(input.config),
        _design(input.design),
        _placement_cache(input.placement_cache),
        _baseline(input.baseline),
        _wrapper(input.wrapper),
        _fast_sta(input.fast_sta),
        _clock_timing_context(input.clock_timing_context),
        _clock(input.clock),
        _timing_owner(input.timing_owner == nullptr ? input.clock : input.timing_owner),
        _clock_tree_builder(&clock_tree_builder),
        _clock_index(input.clock_index),
        _clock_layout(input.clock_layout),
        _boundary_region(input.boundary_region),
        _concise(input.concise),
        _summary(input.summary),
        _synthesis_status(RequireSynthesisSummary(input.summary).domain_status),
        _counters(input.counters)
  {
    if (_config == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock config is null.");
    }
    if (_design == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock design is null.");
    }
    if (_wrapper == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock wrapper is null.");
    }
    if (_fast_sta == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock FastSTA is null.");
    }
    if (_clock == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock clock is null.");
    }
    if (_clock_layout == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock layout is null.");
    }
    if (_summary == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock summary is null.");
    }
    if (_counters == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock counters are null.");
    }
  }
  auto run(std::vector<ClockBuildResult>* prepared_builds = nullptr, std::span<const std::function<void()>> concurrent_roots = {}) -> ClockSynthesisSummary;

 private:
  auto runClockTree() -> ClockSynthesisSummary;
  auto ensureClockSource() -> std::pair<Pin*, Net*>;
  auto formClockTopology(std::size_t valid_sinks) -> bool;
  std::vector<ClockBuildRequest>* _deferred_requests = nullptr;
  std::vector<ClockBuildResult>* _deferred_builds = nullptr;
  std::span<const std::function<void()>> _concurrent_roots;
  std::size_t _valid_sinks = 0U;
  auto synthesizeBoundaryRegions() -> bool;
  auto prepareBoundaryRegion(const ClockPropagationArc& stage, BoundaryRegion& pending, const std::unordered_map<const Pin*, std::string>& suffixes,
                             std::size_t region_count, const std::unordered_set<const Pin*>* region_output_pins = nullptr) -> bool;
  auto publishBoundaryRegion(BoundaryRegion& pending, const std::vector<ClockPropagationArc>& region_arcs, ClockLayoutProjection::Merger& layout_merger)
      -> bool;
  auto sizeBoundaryRegions(std::vector<std::unique_ptr<BoundaryRegion>>& wave, const std::vector<ClockPropagationArc>& region_arcs,
                           const std::map<std::string, ClockGateResize::Choices>& choices, std::size_t& initial_edits) -> void;
  const Config* _config = nullptr;
  Design* _design = nullptr;
  ClockPlacementCache* _placement_cache = nullptr;
  ClockGateResizeBaseline* _baseline = nullptr;
  Wrapper* _wrapper = nullptr;
  FastSTA* _fast_sta = nullptr;
  std::optional<std::size_t> _clock_timing_context;
  Clock* _clock = nullptr;
  const Clock* _timing_owner = nullptr;
  clustering::ClockTreeBuilder* _clock_tree_builder;
  std::size_t _clock_index = 0U;
  ClockLayout* _clock_layout = nullptr;
  bool _boundary_region;
  bool _concise;
  SynthesisTraceSummary* _summary = nullptr;
  SynthesisStatus _synthesis_status;
  ClockSynthesisCounters* _counters = nullptr;
  ClockLayout _clock_layout_fragment;
  std::vector<std::vector<Pin*>> _net_sink_groups;
};
auto ClockSynthesisRun::ensureClockSource() -> std::pair<Pin*, Net*>
{
  auto* clock_source = _clock->get_clock_source();
  auto* clock_source_net = _clock->get_clock_source_net();
  if (clock_source_net == nullptr && clock_source != nullptr) {
    clock_source_net = clock_source->get_net();
    _clock->set_clock_source_net(clock_source_net);
  }
  return {clock_source, clock_source_net};
}
auto ClockSynthesisRun::formClockTopology(std::size_t valid_sinks) -> bool
{
  if (!ClockTopology::formClock(ClockTopologyInput{
          .config = _config,
          .design = _design,
          .wrapper = _wrapper,
          .fast_sta = _fast_sta,
          .clock_timing_context = _clock_timing_context,
          .clock = _clock,
          .clock_index = _clock_index,
          .clock_layout = &_clock_layout_fragment,
          .summary = _summary,
          .synthesis_status = &_synthesis_status,
          .valid_sinks = valid_sinks,
          .net_sink_groups = _net_sink_groups,
          .timing_owner = _timing_owner,
          .build_shared_net =
              [this](ClockBuildRequest request) {
                request.concise = _concise;
                return _clock_tree_builder->buildForNet(request);
              },
          .deferred_requests = _deferred_requests,
          .deferred_builds = _deferred_builds,
      })) {
    return false;
  }
  if (_deferred_requests == nullptr) {
    ClockLayoutProjection::merge(*_clock_layout, std::move(_clock_layout_fragment));
  }
  return true;
}
auto ClockSynthesisRun::run(std::vector<ClockBuildResult>* prepared_builds, std::span<const std::function<void()>> concurrent_roots) -> ClockSynthesisSummary
{
  _deferred_builds = prepared_builds;
  _concurrent_roots = concurrent_roots;
  const auto cleanup = [&] {
    ClockTopology::resetClockTopology(*_design, *_clock);
    return ClockSynthesisSummary{};
  };
  const auto [source, source_net] = ensureClockSource();
  if (source == nullptr || source_net == nullptr) {
    return runClockTree();
  }
  if (const auto failure = ConditionClockNetwork(*_design, *_clock, *_wrapper, *_config, _placement_cache); !failure.empty()) {
    _synthesis_status.appendNoDomain(*_clock, SynthesisStatus::kFailed, _clock->get_loads().size(), _clock->get_loads().size(), failure);
    return cleanup();
  }
  if (!synthesizeBoundaryRegions()) {
    return cleanup();
  }
  const auto result = runClockTree();
  return result.success || result.skipped ? result : cleanup();
}
auto ClockSynthesisRun::runClockTree() -> ClockSynthesisSummary
{
  _clock_layout_fragment.ensureClock(_clock->get_clock_name(), _clock->get_clock_net_name(), _clock_index);
  const bool has_traced_topology
      = std::ranges::any_of(_clock->get_propagation_arcs(), [](const auto& arc) -> bool { return arc.origin == ClockPropagationOrigin::kTracedInput; });
  if (!_boundary_region && has_traced_topology && !_design->get_clock_dag().is_valid() && !_design->rebuildClockDAG()) {
    _synthesis_status.appendNoDomain(*_clock, SynthesisStatus::kFailed, _clock->get_loads().size(), _clock->get_loads().size(),
                                     _design->get_clock_dag().get_status());
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }
  const auto [clock_source, clock_source_net] = ensureClockSource();
  if (clock_source == nullptr) {
    _synthesis_status.appendNoDomain(*_clock, SynthesisStatus::kSkipped, 0U, 0U, "clock source is null");
    CTSLOG.warn(Loc::current(), "Synthesis: skip clock \"", _clock->get_clock_name(), "\" because clock source is null.");
    return ClockSynthesisSummary{.success = false, .skipped = true};
  }
  if (clock_source_net == nullptr) {
    _synthesis_status.appendNoDomain(*_clock, SynthesisStatus::kFailed, 0U, 0U, "clock source net is null");
    CTSLOG.warn(Loc::current(), "Synthesis: clock \"", _clock->get_clock_name(), "\" failed because the clock source net is null.");
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }
  if (!_concise) {
    Monitor authority_monitor;
    EmitInstEditAuthorityReport(_clock->get_clock_name(), CollectInstEditAuthoritySummary(*_design, *_clock));
    CTSLOG.info(Loc::current(), "CTS edit authority: wall_s=", authority_monitor.getElapsedSeconds(), ", cpu_s=", authority_monitor.getCPUSeconds());
  }
  Monitor domain_monitor;
  const auto synthesis_frontier = ClockNetlistOps::deriveSynthesisFrontier(*_clock, _config->get_max_fanout());
  const auto terminal_partition = SinkClassifier::partitionClockSinks(*_clock);
  const auto valid_sinks = terminal_partition.valid_sink_count;
  _counters->hard_macro_sinks += terminal_partition.macro_sinks.size();
  _counters->regular_sinks += terminal_partition.regular_sinks.size();
  if (!_concise) {
    const auto active_domains
        = static_cast<unsigned>(!terminal_partition.macro_sinks.empty()) + static_cast<unsigned>(!terminal_partition.regular_sinks.empty());
    EmitLogTable(Loc::current(), "CTS Sink Domain Overview", {"Clock", "Net", "Valid Sinks", "Hard Macro", "Regular", "Synthesis Frontier", "Active Domains"},
                 {{_clock->get_clock_name(), _clock->get_clock_net_name(), ToLogTableCell(valid_sinks), ToLogTableCell(terminal_partition.macro_sinks.size()),
                   ToLogTableCell(terminal_partition.regular_sinks.size()), ToLogTableCell(synthesis_frontier.pins.size()), ToLogTableCell(active_domains)}});
  }
  if (valid_sinks == 0U) {
    _synthesis_status.appendNoDomain(*_clock, SynthesisStatus::kSkipped, 0U, 0U, "no valid sinks");
    CTSLOG.warn(Loc::current(), "Synthesis: skip clock \"", _clock->get_clock_name(), "\" because no valid sinks are available.");
    return ClockSynthesisSummary{.success = false, .skipped = true};
  }
  ClockLayoutProjection::appendSinkInsts(_clock_layout_fragment, *_clock, _clock_index, terminal_partition.macro_sinks, SinkDomainKind::kHardMacro);
  ClockLayoutProjection::appendSinkInsts(_clock_layout_fragment, *_clock, _clock_index, terminal_partition.regular_sinks, SinkDomainKind::kRegular);
  if (!_concise) {
    CTSLOG.info(Loc::current(), "CTS sink domain preparation: wall_s=", domain_monitor.getElapsedSeconds(), ", cpu_s=", domain_monitor.getCPUSeconds());
  }
  if (synthesis_frontier.isFullyCoveredTracedTopology()) {
    if (!_boundary_region && !_design->get_clock_dag().is_valid() && !_design->rebuildClockDAG()) {
      _synthesis_status.appendNoDomain(*_clock, SynthesisStatus::kFailed, valid_sinks, valid_sinks, _design->get_clock_dag().get_status());
      return ClockSynthesisSummary{.success = false, .skipped = false};
    }
    if (!terminal_partition.macro_sinks.empty()) {
      ++_counters->total_sink_domains;
      _synthesis_status.append(*_clock, SynthesisStatus::kFinished, SinkDomainKind::kHardMacro, valid_sinks, terminal_partition.macro_sinks.size(),
                               "traced_input_fully_covered");
    }
    if (!terminal_partition.regular_sinks.empty()) {
      ++_counters->total_sink_domains;
      _synthesis_status.append(*_clock, SynthesisStatus::kFinished, SinkDomainKind::kRegular, valid_sinks, terminal_partition.regular_sinks.size(),
                               "traced_input_fully_covered");
    }
    ClockLayoutProjection::merge(*_clock_layout, std::move(_clock_layout_fragment));
    return ClockSynthesisSummary{.success = true, .skipped = false};
  }
  // Only uncovered terminal loads are synthesis sinks; top-level traced inputs are
  // boundary pins of the region's first stages and must not enter a sink domain.
  const auto frontier_partition = SinkClassifier::partitionClockSinks(synthesis_frontier.uncovered_terminal_loads);
  if (frontier_partition.valid_sink_count == 0U) {
    _synthesis_status.appendNoDomain(*_clock, SynthesisStatus::kFailed, valid_sinks, 0U, "synthesis frontier has no valid loads");
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }
  _net_sink_groups.clear();
  std::vector<Pin*> domain_sinks = frontier_partition.macro_sinks;
  domain_sinks.insert(domain_sinks.end(), frontier_partition.regular_sinks.begin(), frontier_partition.regular_sinks.end());
  auto grouped_sinks = GroupFrontierSinksByNet(domain_sinks);
  if (!grouped_sinks.has_value() || grouped_sinks->empty()) {
    _synthesis_status.append(*_clock, SynthesisStatus::kFailed, SinkDomainKind::kRegular, valid_sinks, domain_sinks.size(), "shared-net domain unavailable");
    if (_deferred_requests == nullptr) {
      ClockTopology::resetClockTopology(*_design, *_clock);
    }
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }
  _valid_sinks = valid_sinks;
  _net_sink_groups = std::move(*grouped_sinks);
  _counters->total_sink_domains += _net_sink_groups.size();
  return ClockSynthesisSummary{.success = formClockTopology(valid_sinks), .skipped = false};
}

struct BoundaryRegion
{
  BoundaryRegion(const std::string& name, const std::string& net) : clock(name, net) {}

  Clock clock;
  ClockLayout layout;
  ClockSynthesisCounters counters;
  std::vector<ClockBuildRequest> requests;
  std::vector<ClockBuildResult> builds;
  std::unique_ptr<ClockSynthesisRun> run;
  std::exception_ptr error;
  std::size_t index = 0U;
};

auto ClockSynthesisRun::sizeBoundaryRegions(std::vector<std::unique_ptr<BoundaryRegion>>& wave, const std::vector<ClockPropagationArc>& region_arcs,
                                            const std::map<std::string, ClockGateResize::Choices>& choices, std::size_t& initial_edits) -> void
{
  initial_edits = _design->preexisting_clock_edits().gate_resizes.size();
  for (auto& region : wave) {
    const auto& arc = region_arcs[region->index];
    const auto choice = choices.find(arc.inst->get_name());
    if (choice == choices.end() || choice->second.masters.empty()) {
      continue;
    }
    for (auto& request : region->requests) {
      request.concise = region_arcs.size() > 1U;
      request.defer_connections = true;
      const auto size = [&](clustering::ClusterSynthInput& input, const ScopedElectricalLimits& limits, clustering::ClusterSynthMetrics& metrics,
                            clustering::DriverAnchorPullStats& pulls) -> std::optional<ClockBuildResult> {
        if (input.root_net->get_driver() != arc.output_pin) {
          return std::nullopt;
        }
        return ClockGateResize::sizeSource(*_design, *_clock, *_wrapper, *_placement_cache, *_config, *_fast_sta, *_clock_timing_context, choice->second,
                                           limits, input, &metrics, &pulls, _baseline);
      };
      region->builds.push_back(_clock_tree_builder->buildForNet(request, size));
    }
  }
}

auto ClockSynthesisRun::prepareBoundaryRegion(const ClockPropagationArc& stage, BoundaryRegion& pending,
                                              const std::unordered_map<const Pin*, std::string>& suffixes, std::size_t region_count,
                                              const std::unordered_set<const Pin*>* region_output_pins) -> bool
{
  if (!collectBoundaryRegion(*_clock, pending.clock, stage, suffixes.at(stage.output_pin), region_output_pins))
    return false;
  auto& region = pending.clock;
  if (region.get_loads().empty() || SinkClassifier::partitionClockSinks(region).valid_sink_count == 0U)
    return true;

  pending.layout.set_design_dbu_per_um(_clock_layout->get_design_dbu_per_um());
  pending.run = std::make_unique<ClockSynthesisRun>(ClockSynthesisRunInput{.config = _config,
                                                                           .design = _design,
                                                                           .wrapper = _wrapper,
                                                                           .fast_sta = _fast_sta,
                                                                           .clock_timing_context = _clock_timing_context,
                                                                           .clock = &region,
                                                                           .timing_owner = _timing_owner,
                                                                           .clock_index = _clock_index,
                                                                           .clock_layout = &pending.layout,
                                                                           .boundary_region = true,
                                                                           .concise = region_count > 1U,
                                                                           .summary = _summary,
                                                                           .counters = &pending.counters},
                                                    *_clock_tree_builder);
  pending.run->_deferred_requests = &pending.requests;
  const auto result = pending.run->runClockTree();
  if (result.skipped)
    pending.run.reset();
  if (!result.success && !result.skipped) {
    CTSLOG.warn(Loc::current(), "Synthesis: downstream region of clock stage \"", stage.inst->get_name(), "\" failed.");
    return false;
  }
  return true;
}

auto ClockSynthesisRun::publishBoundaryRegion(BoundaryRegion& pending, const std::vector<ClockPropagationArc>& region_arcs,
                                              ClockLayoutProjection::Merger& layout_merger) -> bool
{
  if (pending.run == nullptr)
    return true;
  const auto& stage = region_arcs[pending.index];
  if (!pending.run->_net_sink_groups.empty()) {
    pending.run->_deferred_requests = nullptr;
    pending.run->_deferred_builds = &pending.builds;
    if (!pending.run->formClockTopology(pending.run->_valid_sinks)) {
      CTSLOG.warn(Loc::current(), "Synthesis: downstream region of clock stage \"", stage.inst->get_name(), "\" failed.");
      return false;
    }
  }
  auto& region = pending.clock;
  for (const auto& arc : region.get_propagation_arcs()) {
    if (arc.origin == ClockPropagationOrigin::kSynthesized) {
      if (const auto status = _clock->addPropagationArc(arc); !status.ok()) {
        CTSLOG.warn(Loc::current(), "Synthesis: cannot merge region propagation for \"", stage.inst->get_name(), "\": ", status.message, ".");
        return false;
      }
    }
  }
  for (auto* net : region.get_nets())
    _clock->add_net(net);
  for (auto& layout_clock : pending.layout.get_clocks())
    std::erase_if(layout_clock.insts, [](const auto& inst) { return inst.role == LayoutInstRole::kClockLoad; });
  layout_merger.merge(std::move(pending.layout));
  _counters->total_sink_domains += pending.counters.total_sink_domains;
  return true;
}

auto ClockSynthesisRun::synthesizeBoundaryRegions() -> bool
{
  // An unabsorbed traced buffer/inverter whose output net already violates electrical
  // limits (cap, fanout, or minimum-input driver slew) also starts its own downstream
  // region so CTS buffers its loads rather than leaving residual clock DRVs.
  const auto is_tree_stage = [](ClockPropagationKind kind) { return kind == ClockPropagationKind::kBuffer || kind == ClockPropagationKind::kInverter; };
  const bool has_traced_tree_stage = std::ranges::any_of(_clock->get_propagation_arcs(), [&](const auto& arc) {
    return arc.origin == ClockPropagationOrigin::kTracedInput && is_tree_stage(arc.kind);
  });
  std::unordered_map<std::string, FastStaCapStatus> cap_by_net;
  std::unordered_map<std::string, FastStaFanoutStatus> fanout_by_net;
  std::unordered_map<std::string, double> pin_slew_by_name;
  std::unique_ptr<RouteEstimator> route_estimator;
  if (has_traced_tree_stage && _clock_timing_context && _fast_sta != nullptr) {
    if (const auto scope = _fast_sta->queryClockElectricalScope(*_clock_timing_context)) {
      cap_by_net.reserve(scope->net_ids.size());
      fanout_by_net.reserve(scope->net_ids.size());
      for (const auto net_id : scope->net_ids) {
        if (auto cap = _fast_sta->queryCapStatus(*_clock_timing_context, net_id)) {
          cap_by_net.emplace(cap->net_name, std::move(*cap));
        }
        if (auto fanout = _fast_sta->queryFanoutStatus(*_clock_timing_context, net_id)) {
          fanout_by_net.emplace(fanout->net_name, std::move(*fanout));
        }
      }
      if (const auto slews = _fast_sta->collectSlewStatuses(*_clock_timing_context, scope->node_ids)) {
        pin_slew_by_name.reserve(slews->size());
        for (const auto& status : *slews) {
          pin_slew_by_name.emplace(status.node_name, status.slew_ns);
        }
      }
    }
    if (const auto& layers = _config->get_routing_layers(); !layers.empty()) {
      const auto width = _config->get_wire_width() > 0.0 ? std::optional{_config->get_wire_width()} : std::nullopt;
      const auto technology = _wrapper->queryClockWireTechnology(static_cast<int>(layers.front()), layers, _config);
      route_estimator = std::make_unique<RouteEstimator>(
          _wrapper->queryConfiguredClockRouteSegmentRcAffine(*_config, technology ? &*technology : nullptr),
          _wrapper->queryClockRouteObstructions(layers, width),
          technology ? _wrapper->queryClockPinAccessObstructions(*technology, width) : ClockRouteObstructions{},
          technology ? _wrapper->queryClockWireOccupancy(*technology) : nullptr,
          technology ? std::make_shared<const ClockWireTechnology>(*technology) : nullptr);
    }
  }
  const auto needs_traced_tree_region = [&](const ClockPropagationArc& arc) -> bool {
    if (arc.origin != ClockPropagationOrigin::kTracedInput || !is_tree_stage(arc.kind) || arc.inst == nullptr || arc.output_pin == nullptr) {
      return false;
    }
    const auto* out_net = arc.output_pin->get_net();
    if (out_net == nullptr || out_net->get_loads().empty() || _design->dont_touch_nets().contains(out_net->get_name())
        || _wrapper->isPreexistingRoutedNet(out_net->get_name())) {
      return false;
    }
    if (arc.kind == ClockPropagationKind::kInverter && out_net->get_loads().size() == 1U && out_net->get_ignore_loads().empty()) {
      const auto* boundary = _clock->findPropagationArc(out_net->get_loads().front());
      if (boundary != nullptr && boundary->input_pin == out_net->get_loads().front() && boundary->mode_selected_mux
          && boundary->origin == ClockPropagationOrigin::kTracedInput) {
        return false;
      }
    }
    const auto cap_it = cap_by_net.find(out_net->get_name());
    if (cap_it != cap_by_net.end() && cap_it->second.violated) {
      return true;
    }
    const auto fo_it = fanout_by_net.find(out_net->get_name());
    if (fo_it != fanout_by_net.end() && fo_it->second.violated) {
      return true;
    }
    double effective_load_pf = cap_it == cap_by_net.end() ? 0.0 : cap_it->second.load_cap_pf;
    if (route_estimator != nullptr) {
      std::vector<ClockLoad> loads;
      loads.reserve(out_net->get_loads().size() + out_net->get_ignore_loads().size());
      const auto append_loads = [&](const auto& pins) {
        for (auto* pin : pins) {
          if (pin == nullptr) {
            continue;
          }
          ClockLoad load{};
          load.pin = pin;
          load.access_geom = {.point = pin->get_location(), .pin_layers = _wrapper->queryClockPinLayers(*pin)};
          load.pin_cap_pf = _wrapper->queryPinCapacitance(pin).value_or(0.0);
          loads.push_back(std::move(load));
        }
      };
      append_loads(out_net->get_loads());
      append_loads(out_net->get_ignore_loads());
      if (!loads.empty()) {
        const auto driver_layers = _wrapper->queryClockPinLayers(*arc.output_pin);
        if (const auto route = route_estimator->measure(arc.output_pin->get_location(), loads, driver_layers)) {
          effective_load_pf = std::max(effective_load_pf, route->loadPf());
        }
      }
    }
    const auto cell = FastStaLiberty::extractBufferCell(*_wrapper, arc.inst->get_cell_master());
    double cap_limit_pf = std::numeric_limits<double>::infinity();
    if (cap_it != cap_by_net.end() && cap_it->second.constraint_available && cap_it->second.max_cap_pf > 0.0) {
      cap_limit_pf = std::min(cap_limit_pf, cap_it->second.max_cap_pf);
    }
    if (cap_it != cap_by_net.end() && cap_it->second.driver_max_cap_pf && *cap_it->second.driver_max_cap_pf > 0.0) {
      cap_limit_pf = std::min(cap_limit_pf, *cap_it->second.driver_max_cap_pf);
    }
    if (cell && cell->output_cap_limit_pf > 0.0) {
      cap_limit_pf = std::min(cap_limit_pf, cell->output_cap_limit_pf);
    }
    if (std::isfinite(cap_limit_pf) && effective_load_pf > cap_limit_pf) {
      return true;
    }
    if (effective_load_pf <= 0.0) {
      return false;
    }
    double max_slew_ns = std::numeric_limits<double>::infinity();
    const double buf_tran = _config->get_max_buf_tran();
    const double sink_tran = _config->get_max_sink_tran();
    if (buf_tran > 0.0) {
      max_slew_ns = std::min(max_slew_ns, buf_tran);
    }
    if (sink_tran > 0.0) {
      max_slew_ns = std::min(max_slew_ns, sink_tran);
    }
    if (!std::isfinite(max_slew_ns)) {
      return false;
    }
    double probe_input_slew_ns = std::max(0.0, _config->get_root_input_slew());
    if (arc.input_pin != nullptr && buf_tran > 0.0) {
      if (const auto in_it = pin_slew_by_name.find(Design::getPinFullName(arc.input_pin));
          in_it != pin_slew_by_name.end() && in_it->second > 0.0 && in_it->second <= buf_tran) {
        probe_input_slew_ns = in_it->second;
      }
    }
    if (cell) {
      if (cell->output_slew_limit_ns > 0.0) {
        max_slew_ns = std::min(max_slew_ns, cell->output_slew_limit_ns);
      }
      for (const auto& table : cell->timing_arc.slew_tables) {
        if (const auto out_slew = table.lookup(probe_input_slew_ns, effective_load_pf); out_slew && *out_slew > max_slew_ns) {
          return true;
        }
      }
    }
    return false;
  };
  auto plan = makeBoundaryRegionPlan(*_clock, *_design, needs_traced_tree_region);
  if (!plan)
    return false;
  if (plan->arcs.empty())
    return true;
  auto& region_arcs = plan->arcs;
  const auto choices = _config->get_enable_clock_gate_resize() && _clock_timing_context && _placement_cache
                           ? ClockGateResize::prepare(*_design, *_wrapper, region_arcs)
                           : std::map<std::string, ClockGateResize::Choices>{};
  auto& remaining_children = plan->remaining_children;
  auto ready = plan->ready;
  const auto no_parent = plan->no_parent;
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  ClockLayoutProjection::Merger layout_merger(*_clock_layout);
  std::size_t processed = 0U;
  while (!ready.empty()) {
    std::vector<std::unique_ptr<BoundaryRegion>> wave;
    wave.reserve(ready.size());
    for (const auto index : ready) {
      auto region = std::make_unique<BoundaryRegion>(_clock->get_clock_name(), _clock->get_clock_net_name());
      region->index = index;
      if (!prepareBoundaryRegion(region_arcs[index], *region, plan->suffixes, region_arcs.size(), &plan->region_output_pins))
        return false;
      wave.push_back(std::move(region));
    }
    const auto concurrent_roots = std::exchange(_concurrent_roots, std::span<const std::function<void()>>{});
    std::size_t initial_edits = 0U;
    sizeBoundaryRegions(wave, region_arcs, choices, initial_edits);
    const auto build_region = [&](BoundaryRegion& region) {
      if (!region.builds.empty())
        return;
      region.builds.reserve(region.requests.size());
      for (auto& request : region.requests) {
        request.concise = region_arcs.size() > 1U;
        request.defer_connections = true;
        request.pending_region_nets = &plan->region_output_nets;
        region.builds.push_back(_clock_tree_builder->buildForNet(request));
      }
    };
    if (workers > 1 && wave.size() + concurrent_roots.size() > 1U) {
#pragma omp parallel for schedule(dynamic) num_threads(workers) if (!omp_in_parallel())
      for (std::ptrdiff_t i = 0; i < std::ssize(wave) + std::ssize(concurrent_roots); ++i) {
        if (i < std::ssize(concurrent_roots))
          concurrent_roots[i]();
        else {
          auto& region = *wave[i - std::ssize(concurrent_roots)];
          try {
            build_region(region);
          } catch (...) {
            region.error = std::current_exception();
          }
        }
      }
    } else {
      for (const auto& build : concurrent_roots)
        build();
      for (auto& region : wave)
        build_region(*region);
    }
    const bool first_wave = processed == 0U;
    ready.clear();
    for (auto& region : wave) {
      if (region->error)
        std::rethrow_exception(region->error);
      if (!publishBoundaryRegion(*region, region_arcs, layout_merger))
        return false;
      const auto ancestor = plan->parent[region->index];
      if (ancestor != no_parent && --remaining_children[ancestor] == 0U)
        ready.push_back(ancestor);
    }
    if (initial_edits != _design->preexisting_clock_edits().gate_resizes.size() && !_placement_cache->refreshOccupied(*_design, *_wrapper)) {
      CTSLOG.warn(Loc::current(), "Clock gate placement update failed for ", _clock->get_clock_name());
      return false;
    }
    _clock_tree_builder->publishBoundaryWindows();
    processed += wave.size();
    std::ranges::sort(ready);
    if (first_wave && !ready.empty()) {
      wave.clear();
      (void) Utility::releaseMemory();
    }
  }
  if (processed != region_arcs.size()) {
    CTSLOG.warn(Loc::current(), "Synthesis: boundary region dependencies contain a cycle.");
    return false;
  }
  if (!_design->get_clock_dag().is_valid() && !_design->rebuildClockDAG()) {
    CTSLOG.warn(Loc::current(), "Synthesis: merged boundary graph is invalid: ", _design->get_clock_dag().get_status());
    return false;
  }
  return true;
}

auto PlaceSynthesisCandidate(Design& design, Wrapper& wrapper, ClockLayout& layout, ClockPlacementCache& placement_cache) -> ClockCellPlacementStatus
{
  std::vector<ClockCellPlacementTarget> targets;
  std::unordered_set<std::string> names;
  for (const auto* clock : design.get_clocks()) {
    if (clock == nullptr)
      continue;
    for (const auto& arc : clock->get_propagation_arcs()) {
      if (arc.origin != ClockPropagationOrigin::kSynthesized)
        continue;
      if (arc.inst == nullptr)
        return {.failure_reason = "synthesis_cell_binding_unavailable"};
      if (names.insert(arc.inst->get_name()).second)
        targets.push_back({.inst_name = arc.inst->get_name(), .required_pose = std::nullopt});
    }
  }
  const auto plan = PlanClockCellPlacements(design, wrapper, targets, true, &placement_cache);
  if (!plan.success)
    return {.failure_reason = plan.failure_reason};
  auto applied = ApplyClockCellPlacementPlan(design, plan, &placement_cache);
  if (!applied.valid || plan.updates.empty())
    return applied;
  std::unordered_map<std::string, const ClockCellPlacementUpdate*> by_name;
  for (const auto& update : plan.updates)
    by_name.emplace(update.inst_name, &update);
  for (auto& clock : layout.get_clocks())
    for (auto& inst : clock.insts) {
      const auto found = by_name.find(inst.inst_name);
      if (found == by_name.end())
        continue;
      const auto& update = *found->second;
      inst.cell_master = update.cell_master;
      inst.origin = update.placement.origin;
      inst.width_dbu = update.placement.geometry.width_dbu;
      inst.height_dbu = update.placement.geometry.height_dbu;
    }
  const auto refreshed = ClockLayoutProjection::refreshNetGeometry(layout, design);
  if (!refreshed.ok())
    return {.failure_reason = refreshed.failure_reason};
  CTSLOG.info(Loc::current(), "Synthesis clock-cell legalization: cells=", plan.updates.size(),
              ", moved=", std::ranges::count_if(plan.updates, [](const auto& update) {
                return update.original_origin != update.placement.origin || update.original_orientation != update.placement.orientation;
              }));
  CTSLOG.info(Loc::current(), "Synthesis row shifts: cells=", std::ranges::count_if(design.preexisting_clock_edits().inst_edits, [](const auto& item) {
                return item.second.slot_width_dbu > 0;
              }));
  return {.valid = true, .failure_reason = {}};
}

}  // namespace

auto CommitSynthesisCandidate(DataManager& data_manager, std::unique_ptr<Design> design, ClockLayout clock_layout, SynthesisTraceSummary summary,
                              DataManagerStatus& commit_status, ScopedFastStaContext* reusable_routes, OptimizationSummary* optimization,
                              bool reject_electrical_regression, ScopedFastStaContext* verified_timing) -> SynthesisTraceSummary
{
  summary.commit_status = "committed";
  commit_status = data_manager.commitSynthesis(std::move(design), std::move(clock_layout), summary, true, reusable_routes, optimization,
                                               reject_electrical_regression, verified_timing);
  if (!commit_status.ok()) {
    summary.success = false;
    summary.outcome = SynthesisOutcome::kFailed;
    summary.failure_reason = commit_status.message;
    summary.commit_status = "rejected";
  }
  return summary;
}

namespace {

auto IsTreeStage(ClockPropagationKind kind) -> bool
{
  return kind == ClockPropagationKind::kBuffer || kind == ClockPropagationKind::kInverter;
}

struct IndependentRoot
{
  std::vector<Pin*> sinks;
  ClockBuildRequest request;
  std::vector<ClockBuildResult> builds;
  std::unique_ptr<clustering::ClusterPreparation> preparation;
  std::unique_ptr<clustering::ClockTreeBuilder> builder;
  std::exception_ptr error;
};

struct IndependentRootPreparation
{
  std::vector<IndependentRoot> roots;
  std::vector<std::size_t> build_order;
  std::shared_ptr<std::mutex> shared_preparation;
  const Clock* region_owner = nullptr;
  std::size_t region_owner_index = 0U;
  std::vector<FastStaClockPathCapture> boundary_paths;
  std::vector<std::function<void()>> concurrent_roots;
};

auto OwnClockNets(const Clock& clock, std::size_t clock_index, std::size_t clock_count, std::unordered_map<const Net*, std::size_t>& net_owner) -> void
{
  const auto own = [&](const Net* net) {
    if (net != nullptr) {
      const auto [where, inserted] = net_owner.try_emplace(net, clock_index);
      if (!inserted && where->second != clock_index)
        where->second = clock_count;
    }
  };
  own(clock.get_clock_source_net());
  if (const auto* source = clock.get_clock_source())
    own(source->get_net());
  for (const auto* net : clock.get_nets())
    own(net);
  for (const auto* load : clock.get_loads()) {
    if (load != nullptr)
      own(load->get_net());
  }
  for (const auto& arc : clock.get_propagation_arcs()) {
    for (const auto* pin : {arc.input_pin, arc.output_pin}) {
      if (pin != nullptr)
        own(pin->get_net());
    }
  }
}

auto PrepareIndependentRoots(const std::vector<Clock*>& clocks, Design& design, Wrapper& wrapper, FastSTA& fast_sta, const Config& config,
                             ClockPlacementCache& placement_cache, std::shared_ptr<const clustering::ClusterPhysicalFacts>& physical_facts)
    -> IndependentRootPreparation
{
  IndependentRootPreparation preparation;
  preparation.roots.resize(clocks.size());
  preparation.shared_preparation = std::make_shared<std::mutex>();
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (workers > 1 && !omp_in_parallel() && clocks.size() > 1U && wrapper.is_design_ready() && wrapper.queryDbUnit()) {
    std::unordered_map<const Net*, std::size_t> net_owner;
    for (std::size_t i = 0U; i < clocks.size(); ++i) {
      const auto* clock = clocks[i];
      if (clock != nullptr)
        OwnClockNets(*clock, i, clocks.size(), net_owner);
    }
    for (std::size_t i = 0U; i < clocks.size(); ++i) {
      const auto* clock = clocks[i];
      if (clock == nullptr || !clock->get_propagation_arcs().empty() || clock->get_clock_source() == nullptr)
        continue;
      auto* root = clock->get_clock_source_net();
      if (root == nullptr || root->get_driver() != clock->get_clock_source() || net_owner.at(root) != i || design.dont_touch_nets().contains(root->get_name())
          || wrapper.isPreexistingRoutedNet(root->get_name()))
        continue;
      const auto frontier = ClockNetlistOps::deriveSynthesisFrontier(*clock, config.get_max_fanout());
      const auto sinks = SinkClassifier::partitionClockSinks(frontier.uncovered_terminal_loads);
      if (sinks.valid_sink_count == 0U || frontier.isFullyCoveredTracedTopology() || SinkClassifier::partitionClockSinks(*clock).valid_sink_count == 0U)
        continue;
      auto group = sinks.macro_sinks;
      group.insert(group.end(), sinks.regular_sinks.begin(), sinks.regular_sinks.end());
      if (!std::ranges::all_of(group, [&](const auto* pin) { return pin != nullptr && pin->get_net() == root; }))
        continue;
      auto& pending = preparation.roots[i];
      pending.sinks = std::move(group);
      pending.request = {.wrapper = &wrapper,
                         .config = &config,
                         .fast_sta = &fast_sta,
                         .timing_context = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name()),
                         .timing_owner = clock,
                         .design = &design,
                         .root_net = root,
                         .sinks = pending.sinks,
                         .name_prefix = ClockNetlistOps::makeSinkDomainPrefix(*clock, i, SinkDomainKind::kRegular) + clock->get_synthesis_region_suffix(),
                         .defer_connections = true};
      pending.preparation = std::make_unique<clustering::ClusterPreparation>(clustering::ClusterPreparation{placement_cache, physical_facts, {}, {}, {}});
      pending.builder
          = std::make_unique<clustering::ClockTreeBuilder>(CTSDM.getTimingConstraints(), pending.preparation.get(), preparation.shared_preparation.get());
      preparation.build_order.push_back(i);
    }
  }
  const auto region_owner = std::ranges::find_if(clocks, [](const Clock* clock) {
    return clock != nullptr && std::ranges::any_of(clock->get_propagation_arcs(), [](const auto& arc) { return !IsTreeStage(arc.kind); });
  });
  preparation.region_owner = region_owner == clocks.end() ? nullptr : *region_owner;
  preparation.region_owner_index = static_cast<std::size_t>(region_owner - clocks.begin());
  if (region_owner != clocks.end() && clocks.size() > 1U && !omp_in_parallel()) {
    std::vector<FastStaContextId> contexts;
    for (const auto* clock : clocks) {
      if (!clock)
        break;
      const auto id = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
      if (!id)
        break;
      contexts.push_back(*id);
      preparation.boundary_paths.push_back({.clock_name = clock->get_clock_name(), .limits = {}});
    }
    Monitor paths_monitor;
    if (contexts.size() != clocks.size() || !fast_sta.collectSharedClockPathLimits(contexts, preparation.boundary_paths)) {
      preparation.boundary_paths.clear();
    } else {
      CTSLOG.info(Loc::current(), "CTS shared boundary paths: clocks=", preparation.boundary_paths.size(), ", wall_s=", paths_monitor.getElapsedSeconds(),
                  ", cpu_s=", paths_monitor.getCPUSeconds());
    }
  }
  return preparation;
}

auto ScheduleIndependentRoots(IndependentRootPreparation& preparation, int workers) -> void
{
  const auto build_root = [&](std::size_t index) {
    auto& pending = preparation.roots[index];
    try {
      pending.builds.push_back(pending.builder->buildForNet(pending.request));
    } catch (...) {
      pending.error = std::current_exception();
    }
  };
  constexpr std::size_t parallel_root_load_threshold = 1024U;
  const auto is_large_root = [&](std::size_t index) { return preparation.roots[index].sinks.size() >= parallel_root_load_threshold; };
  const auto first_wave_root = std::ranges::upper_bound(preparation.build_order, preparation.region_owner_index);
  if (first_wave_root != preparation.build_order.end()) {
    for (auto root = first_wave_root; root != preparation.build_order.end(); ++root) {
      if (is_large_root(*root))
        build_root(*root);
      else
        preparation.concurrent_roots.emplace_back([&, index = *root] { build_root(index); });
    }
  } else if (preparation.build_order.size() > 1U) {
    std::vector<std::size_t> small_roots;
    for (const auto index : preparation.build_order) {
      if (is_large_root(index))
        build_root(index);
      else
        small_roots.push_back(index);
    }
    CTSLOG.info(Loc::current(), "CTS independent clock roots: jobs=", small_roots.size(), ", workers=", small_roots.size() > 1U ? workers : 1);
#pragma omp parallel for schedule(dynamic) num_threads(workers) if (!omp_in_parallel() && workers > 1 && small_roots.size() > 1U)
    for (std::ptrdiff_t job = 0; job < std::ssize(small_roots); ++job)
      build_root(small_roots[job]);
  }
}

auto SynthesizeClockDomains(const std::vector<Clock*>& clocks, Design& design, Wrapper& wrapper, FastSTA& fast_sta, const Config& config,
                            ClockLayout& clock_layout, ClockPlacementCache& placement_cache, ClockGateResizeBaseline& before_gate_resizes,
                            std::shared_ptr<const clustering::ClusterPhysicalFacts>& physical_facts, IndependentRootPreparation& preparation,
                            SynthesisTraceSummary& summary, ClockSynthesisCounters& synthesis_counters, std::size_t& successful_clocks,
                            std::size_t& skipped_clocks, std::size_t& failed_clocks) -> void
{
  for (std::size_t clock_index = 0; clock_index < clocks.size(); ++clock_index) {
    auto* clock = clocks.at(clock_index);
    if (clock == nullptr) {
      ++skipped_clocks;
      summary.domain_status.push_back(ClockSynthStatus{.clock_name = {},
                                                       .clock_net_name = {},
                                                       .status = "skipped",
                                                       .sink_domain = "none",
                                                       .valid_sink_count = 0U,
                                                       .sink_domain_sink_count = 0U,
                                                       .detail = "clock pointer is null"});
      continue;
    }
    const auto sink_partition = SinkClassifier::partitionClockSinks(*clock);
    if (sink_partition.valid_sink_count > 0U && wrapper.is_design_ready()) {
      const auto dbu_per_um = wrapper.queryDbUnit();
      if (!dbu_per_um.has_value()) {
        CTSLOG.warn(Loc::current(), "Synthesis: clock \"", clock->get_clock_name(), "\" failed because DBU-per-micron is unavailable.");
        ++failed_clocks;
        summary.domain_status.push_back(ClockSynthStatus{.clock_name = clock->get_clock_name(),
                                                         .clock_net_name = clock->get_clock_net_name(),
                                                         .status = "failed",
                                                         .sink_domain = "none",
                                                         .valid_sink_count = sink_partition.valid_sink_count,
                                                         .sink_domain_sink_count = 0U,
                                                         .detail = "dbu_per_um_unavailable"});
        continue;
      }
      clock_layout.set_design_dbu_per_um(*dbu_per_um);
    }
    const auto clock_timing_context = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
    clustering::ClusterPreparation clock_preparation{placement_cache, physical_facts, {}, {}, {}};
    clustering::ClockTreeBuilder clock_tree_builder{CTSDM.getTimingConstraints(), &clock_preparation, preparation.shared_preparation.get(),
                                                    preparation.boundary_paths.empty() ? nullptr : &preparation.boundary_paths[clock_index].limits};
    ClockSynthesisRun clock_synthesis(ClockSynthesisRunInput{.config = &config,
                                                             .design = &design,
                                                             .placement_cache = &placement_cache,
                                                             .baseline = &before_gate_resizes,
                                                             .wrapper = &wrapper,
                                                             .fast_sta = &fast_sta,
                                                             .clock_timing_context = clock_timing_context,
                                                             .clock = clock,
                                                             .clock_index = clock_index,
                                                             .clock_layout = &clock_layout,
                                                             .summary = &summary,
                                                             .counters = &synthesis_counters},
                                      clock_tree_builder);
    auto& pending = preparation.roots[clock_index];
    if (pending.error)
      std::rethrow_exception(pending.error);
    const bool built = !pending.builds.empty();
    const std::span<const std::function<void()>> wave_roots
        = clock == preparation.region_owner ? std::span(preparation.concurrent_roots) : std::span<const std::function<void()>>{};
    if (!wave_roots.empty())
      CTSLOG.info(Loc::current(), "CTS independent clock roots in boundary wave: jobs=", wave_roots.size());
    const auto clock_summary = clock_synthesis.run(built ? &pending.builds : nullptr, wave_roots);
    (built ? *pending.builder : clock_tree_builder).logDriverPulls(clock->get_clock_name());
    pending = {};
    if (!preparation.boundary_paths.empty())
      preparation.boundary_paths[clock_index].limits = {};
    if (clock_summary.success)
      ++successful_clocks;
    else if (clock_summary.skipped)
      ++skipped_clocks;
    else
      ++failed_clocks;
  }
}

template <typename Callback>
auto RunSynthesis(const Callback& on_synthesis_complete, bool track_sizing_edits) -> SynthesisTraceSummary
{
  Monitor monitor;
  CTSLOG.info(Loc::current(), "Starting CTS synthesis...");
  CTSLOG.info(Loc::current(), "CTS cluster memory: stage=before_design_clone, rss_mib=", Utility::currentRssMb().value_or(0.0));
  auto local_design = CTSDM.cloneDesign();
  CTSLOG.info(Loc::current(), "CTS cluster memory: stage=design_clone, rss_mib=", Utility::currentRssMb().value_or(0.0));
  ClockLayout clock_layout;
  const auto& config = CTSDM.getConfig();
  auto& design = *local_design;
  auto& wrapper = CTSDM.getWrapper();
  auto& fast_sta = CTSDM.getFastSTA();
  clock_layout.reset();
  // A hard macro is closed to the clock wires of the layers it obstructs. Every tree built and
  // every length measured from here on follows the routes those macros leave open.
  {
    const auto width = config.get_wire_width() > 0.0 ? std::optional{config.get_wire_width()} : std::nullopt;
    Monitor obstruction_monitor;
    auto obstructions = wrapper.queryClockRouteObstructions(config.get_routing_layers(), width);
    const auto query_wall_s = obstruction_monitor.getElapsedSeconds();
    std::set<std::int64_t> xs;
    std::set<std::int64_t> ys;
    for (const auto* regions : {&obstructions.vertical_blocked, &obstructions.horizontal_blocked, &obstructions.via_blocked}) {
      for (const auto& rect : *regions) {
        xs.insert({rect.xmin, rect.xmax});
        ys.insert({rect.ymin, rect.ymax});
      }
    }
    CTSLOG.info(Loc::current(), "Clock route obstructions: vertical_regions=", obstructions.vertical_blocked.size(),
                " horizontal_regions=", obstructions.horizontal_blocked.size(), " via_regions=", obstructions.via_blocked.size(), " distinct_x=", xs.size(),
                " distinct_y=", ys.size(), " query_wall_s=", query_wall_s);
    Router::installClockRouteObstructions(std::move(obstructions));
  }
  CTSLOG.info(Loc::current(), "CTS cluster memory: stage=route_obstructions, rss_mib=", Utility::currentRssMb().value_or(0.0));
  SynthesisTraceSummary summary;
  summary.domain_status.clear();
  auto clocks = design.get_clocks();
  // Restore the candidate design before any clock starts rebuilding. Shared input
  // branches must never expose a mix of previous-round and new synthesized cells.
  for (auto* clock : clocks) {
    if (clock != nullptr) {
      ClockTopology::resetClockTopology(design, *clock);
    }
  }
  CTSLOG.info(Loc::current(), "CTS synthesis preparation: wall_s=", monitor.getElapsedSeconds(), ", cpu_s=", monitor.getCPUSeconds());
  const std::size_t total_clocks = clocks.size();
  std::size_t successful_clocks = 0U;
  std::size_t skipped_clocks = 0U;
  std::size_t failed_clocks = 0U;
  ClockSynthesisCounters synthesis_counters;
  ClockPlacementCache placement_cache;
  ClockGateResizeBaseline before_gate_resizes;
  std::shared_ptr<const clustering::ClusterPhysicalFacts> physical_facts;

  auto independent_roots = PrepareIndependentRoots(clocks, design, wrapper, fast_sta, config, placement_cache, physical_facts);
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  ScheduleIndependentRoots(independent_roots, workers);
  SynthesizeClockDomains(clocks, design, wrapper, fast_sta, config, clock_layout, placement_cache, before_gate_resizes, physical_facts, independent_roots,
                         summary, synthesis_counters, successful_clocks, skipped_clocks, failed_clocks);

  CTSLOG.info(Loc::current(), "CTS after clustering and materialization: rss_mib=", Utility::currentRssMb().value_or(0.0));
  summary.total_clocks = total_clocks;
  summary.successful_clocks = successful_clocks;
  summary.skipped_clocks = skipped_clocks;
  summary.failed_clocks = failed_clocks;
  summary.success = successful_clocks > 0U && failed_clocks == 0U;
  if (total_clocks == 0U) {
    // An explicitly empty SDC is a valid no-clock session, not a failure.
    summary.outcome = SynthesisOutcome::kNoOp;
    summary.no_op_reason = "no_clocks_discovered";
  } else if (successful_clocks == 0U) {
    // Clocks were declared, so CTS was asked for a clock tree and built none: every
    // clock was either skipped for want of a source or of valid sinks, or it failed.
    // Reporting that as a no-op let the flow commit the untouched design and left
    // downstream tools treating an unmodified netlist as a CTS result.
    summary.outcome = SynthesisOutcome::kFailed;
    summary.failure_reason = skipped_clocks > 0U && failed_clocks == 0U ? "no_clock_tree_built:all_clocks_skipped" : "no_clock_tree_built";
  } else {
    summary.outcome = summary.success ? SynthesisOutcome::kFinished : SynthesisOutcome::kFailed;
  }
  summary.total_sink_domains = synthesis_counters.total_sink_domains;
  summary.hard_macro_sinks = synthesis_counters.hard_macro_sinks;
  summary.regular_sinks = synthesis_counters.regular_sinks;
  if (summary.success) {
    Monitor projection_monitor;
    (void) Utility::releaseMemory();
    const auto projection = ClockLayoutProjection::appendPreservedInputNets(clock_layout, design, CTSDM.getDesign(), wrapper);
    CTSLOG.info(Loc::current(), "CTS preserved input projection: wall_s=", projection_monitor.getElapsedSeconds(),
                ", cpu_s=", projection_monitor.getCPUSeconds());
    if (!projection.ok()) {
      summary.success = false;
      summary.outcome = SynthesisOutcome::kFailed;
      summary.failure_reason = projection.failure_reason;
    }
  }
  if (summary.success) {
    Monitor placement_monitor;
    const auto placement = PlaceSynthesisCandidate(design, wrapper, clock_layout, placement_cache);
    CTSLOG.info(Loc::current(), "CTS synthesis legalization: cpu_s=", placement_monitor.getCPUSeconds(), ", wall_s=", placement_monitor.getElapsedSeconds(),
                ", success=", placement.valid);
    if (!placement.valid) {
      summary.success = false;
      summary.outcome = SynthesisOutcome::kFailed;
      summary.failure_reason = "synthesis_clock_cell_placement_failed:" + placement.failure_reason;
    }
  }
  placement_cache.releaseInputInstances();
  physical_facts.reset();
  wrapper.releaseClockSignalBounds();
  // Keep the fixed macro bypass keepouts and special-net metal for CP1.
  // The synthesis candidate has not been written to iDB at this point.
  OptimizationSummary optimization_summary;
  ScopedFastStaContext final_routes;
  ScopedFastStaContext final_timing;
  std::vector<std::pair<std::string, std::string>> resized_clocks;
  if (summary.success) {
    if constexpr (!std::is_same_v<Callback, std::nullptr_t>) {
      if (on_synthesis_complete) {
        on_synthesis_complete();
      }
    }
    const auto memory = Utility::releaseMemory();
    CTSLOG.info(Loc::current(), "CTS after legalization: rss_before_trim_mib=", memory.rss_before_mb, ", rss_after_trim_mib=", memory.rss_after_mb);
    optimization_summary = optimization::OptimizeClockTree(CTSDM, local_design, clock_layout, track_sizing_edits, &final_routes, &placement_cache, nullptr,
                                                           &before_gate_resizes, &resized_clocks, &final_timing);
    if (!optimization_summary.success) {
      summary.success = false;
      summary.outcome = SynthesisOutcome::kFailed;
      summary.failure_reason = optimization_summary.reason;
    }
  }
  placement_cache.release();
  wrapper.releaseClockSynthesisGeometry();
  const auto synthesized_object_counts = CountSynthesizedObjects(*local_design);
  summary.inserted_inst_count = synthesized_object_counts.insts;
  summary.inserted_net_count = synthesized_object_counts.nets;
  clock_layout.markSynthesisComplete(summary.success);

  DataManagerStatus commit_status;
  bool commit_attempted = false;
  if (summary.outcome != SynthesisOutcome::kFailed) {
    const auto memory = Utility::releaseMemory();
    CTSLOG.info(Loc::current(), "CTS before commit: rss_before_trim_mib=", memory.rss_before_mb, ", rss_after_trim_mib=", memory.rss_after_mb);
    std::ifstream status("/proc/self/status");
    std::string resident;
    for (std::string line; std::getline(status, line);) {
      if (line.starts_with("VmHWM:") || line.starts_with("RssAnon:") || line.starts_with("RssFile:") || line.starts_with("RssShmem:")) {
        if (!resident.empty()) {
          resident += ", ";
        }
        resident += line;
      }
    }
    if (!resident.empty()) {
      CTSLOG.info(Loc::current(), "CTS resident memory before commit: ", resident);
    }
    commit_attempted = true;
    const auto before_commit = summary;
    summary = CommitSynthesisCandidate(CTSDM, std::move(local_design), std::move(clock_layout), std::move(summary), commit_status, &final_routes,
                                       before_commit.outcome == SynthesisOutcome::kFinished ? &optimization_summary : nullptr,
                                       before_gate_resizes.design != nullptr, &final_timing);
    final_routes.reset();
    final_timing.reset();
    if (!commit_status.ok() && before_gate_resizes.design != nullptr) {
      resized_clocks.clear();
      CTSLOG.warn(Loc::current(), "Clock gate resize publication rejected: ", commit_status.message, ". Publishing the certified tree.");
      before_gate_resizes.layout.markSynthesisComplete(before_commit.success);
      summary = CommitSynthesisCandidate(CTSDM, std::move(before_gate_resizes.design), std::move(before_gate_resizes.layout), before_commit, commit_status,
                                         &before_gate_resizes.routes, &optimization_summary);
    }
    if (commit_status.ok() && summary.outcome == SynthesisOutcome::kFinished) {
      for (const auto& [clock_name, net_name] : resized_clocks) {
        const auto context = CTSDM.getClockTimingContext(clock_name, net_name);
        const auto timing = context ? fast_sta.clockTimingView(*context) : std::nullopt;
        if (!timing) {
          continue;
        }
        double sum_ns = 0.0;
        std::size_t sink_count = 0U;
        timing->visitSinks([&](FastStaClockPinTiming pin) {
          std::optional<double> arrival;
          pin.visitStates([&](const FastStaClockGraphTimingState& state) {
            if (state.analysis == FastStaClockGraphAnalysis::kLate && state.source_transition == FastStaClockGraphTransition::kRise
                && std::isfinite(state.arrival_ns) && std::isfinite(state.slew_ns)) {
              arrival = std::max(arrival.value_or(state.arrival_ns), state.arrival_ns);
            }
          });
          if (arrival) {
            sum_ns += *arrival;
            ++sink_count;
          }
        });
        if (sink_count > 0U) {
          CTSLOG.info(Loc::current(), "Clock gate resize committed sink metrics: clock=", clock_name, ", late_rise_sinks=", sink_count,
                      ", late_rise_mean_ns=", sum_ns / static_cast<double>(sink_count));
        }
      }
      CTSDM.setOptimizationSummary(std::move(optimization_summary));
    }
  }

  EmitLogTable(Loc::current(), "CTS Clock Tree Synthesis Overview", {"Metric", "Value"},
               {{"Outcome", synthesisOutcomeName(summary.outcome)},
                {"Success", ToLogTableCell(summary.success)},
                {"Total Clocks", ToLogTableCell(summary.total_clocks)},
                {"Successful Clocks", ToLogTableCell(summary.successful_clocks)},
                {"Skipped Clocks", ToLogTableCell(summary.skipped_clocks)},
                {"Failed Clocks", ToLogTableCell(summary.failed_clocks)},
                {"Sink Domains", ToLogTableCell(summary.total_sink_domains)},
                {"Hard Macro Sinks", ToLogTableCell(summary.hard_macro_sinks)},
                {"Regular Sinks", ToLogTableCell(summary.regular_sinks)},
                {"Topology Levels", ToLogTableCell(summary.topology_level_count)},
                {"Topology Depth", ToLogTableCell(summary.topology_depth)},
                {"Inserted Instances", ToLogTableCell(summary.inserted_inst_count)},
                {"Inserted Nets", ToLogTableCell(summary.inserted_net_count)},
                {"Inserted Topology Buffers", ToLogTableCell(summary.topology_inserted_buffer_count)},
                {"Inserted Topology Nets", ToLogTableCell(summary.topology_inserted_net_count)},
                {"Commit Status", summary.commit_status},
                {"No-op Reason", summary.no_op_reason.empty() ? "n/a" : summary.no_op_reason},
                {"Failure Reason", summary.failure_reason.empty() ? "n/a" : summary.failure_reason}});

  LogTableRows domain_rows;
  for (const auto& status : summary.domain_status) {
    domain_rows.push_back({status.clock_name.empty() ? "n/a" : status.clock_name, status.clock_net_name.empty() ? "n/a" : status.clock_net_name,
                           status.sink_domain, status.status, ToLogTableCell(status.valid_sink_count), ToLogTableCell(status.sink_domain_sink_count),
                           status.detail.empty() ? "n/a" : status.detail});
  }
  EmitLogTable(Loc::current(), "CTS Clock Tree Sink Domains", {"Clock", "Net", "Domain", "Status", "Valid", "Domain Sinks", "Detail"}, domain_rows);

  if (commit_attempted && !commit_status.ok()) {
    LogTableRows issue_rows;
    constexpr std::size_t max_commit_issues = 8U;
    for (std::size_t issue_index = 0; issue_index < std::min(max_commit_issues, commit_status.graph_issues.size()); ++issue_index) {
      const auto& issue = commit_status.graph_issues.at(issue_index);
      issue_rows.push_back({ClockGraphIssueCodeName(issue.code), issue.clock_name.empty() ? "n/a" : issue.clock_name,
                            issue.object_name.empty() ? "n/a" : issue.object_name, issue.message.empty() ? "n/a" : issue.message});
    }
    if (issue_rows.empty()) {
      issue_rows.push_back({"commit_error", "n/a", "n/a", commit_status.message});
    }
    EmitLogTable(Loc::current(), "CTS Synthesis Commit Diagnostics", {"Code", "Clock", "Object", "Detail"}, issue_rows);
    CTSLOG.warn(Loc::current(), "CTS synthesis commit failed: ", commit_status.message);
  }
  CTSLOG.info(Loc::current(), "Completed CTS synthesis", monitor.getStatsInfo());
  return summary;
}

}  // namespace

auto Synthesis::run() -> SynthesisTraceSummary
{
  return RunSynthesis(nullptr, false);
}

auto Synthesis::run(std::function<void()> on_synthesis_complete, bool track_sizing_edits) -> SynthesisTraceSummary
{
  return RunSynthesis(on_synthesis_complete, track_sizing_edits);
}

}  // namespace icts
