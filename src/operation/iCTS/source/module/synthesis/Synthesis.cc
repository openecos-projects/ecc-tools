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
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockDAG.hh"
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
#include "synthesis/GatedBranchBalance.hh"
#include "synthesis/distribution/ClockDistribution.hh"
#include "synthesis/htree/characterization/library/CharacterizationLibrary.hh"
#include "synthesis/realization/ClockTreeRealization.hh"
#include "synthesis/topology/Topology.hh"
#include "synthesis/topology/layout/ClockLayoutBuilder.hh"
#include "synthesis/trace/domain_status/DomainStatusRecorder.hh"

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
  Wrapper* wrapper = nullptr;
  FastSTA* fast_sta = nullptr;
  Clock* clock = nullptr;
  std::size_t clock_index = 0U;
  ClockLayout* clock_layout = nullptr;
  bool boundary_region = false;
  bool concise = false;
  SynthesisTraceSummary* summary = nullptr;
  ClockSynthesisCounters* counters = nullptr;
  CharacterizationLibrary* characterization_library = nullptr;
};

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

class ClockSynthesisRun
{
 public:
  explicit ClockSynthesisRun(const ClockSynthesisRunInput& input)
      : _config(input.config),
        _design(input.design),
        _placement_cache(input.placement_cache),
        _wrapper(input.wrapper),
        _fast_sta(input.fast_sta),
        _clock(input.clock),
        _clock_index(input.clock_index),
        _clock_layout(input.clock_layout),
        _boundary_region(input.boundary_region),
        _concise(input.concise),
        _summary(input.summary),
        _status_recorder(RequireSynthesisSummary(input.summary).domain_status),
        _counters(input.counters),
        _characterization_library(input.characterization_library)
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
    if (_characterization_library == nullptr) {
      CTSLOG.error(Loc::current(), "Synthesis: per-clock characterization library is null.");
    }
  }

  auto run(std::vector<ClockBuildResult>* prepared_builds = nullptr, std::span<const std::function<void()>> concurrent_roots = {}) -> ClockSynthesisSummary;

 private:
  auto runClockTree() -> ClockSynthesisSummary;
  auto ensureClockSource() -> std::pair<Pin*, Net*>;
  auto prepareSinkDomain(SinkDomainKind sink_domain, const std::vector<Pin*>& sinks, std::size_t valid_sinks) -> bool;
  auto formClockTopology(std::size_t valid_sinks) -> bool;
  std::vector<ClockBuildRequest>* _deferred_requests = nullptr;
  std::vector<ClockBuildResult>* _deferred_builds = nullptr;
  std::span<const std::function<void()>> _concurrent_roots;
  std::size_t _valid_sinks = 0U;
  auto synthesizeBoundaryRegions() -> bool;

  const Config* _config = nullptr;
  Design* _design = nullptr;
  ClockPlacementCache* _placement_cache = nullptr;
  Wrapper* _wrapper = nullptr;
  FastSTA* _fast_sta = nullptr;
  Clock* _clock = nullptr;
  std::size_t _clock_index = 0U;
  ClockLayout* _clock_layout = nullptr;
  bool _boundary_region;
  bool _concise;
  SynthesisTraceSummary* _summary = nullptr;
  DomainStatusRecorder _status_recorder;
  ClockSynthesisCounters* _counters = nullptr;
  CharacterizationLibrary* _characterization_library = nullptr;
  ClockLayout _per_clock_layout;
  std::vector<ClockDistributionContext> _sink_domain_contexts;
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

auto ClockSynthesisRun::prepareSinkDomain(SinkDomainKind sink_domain, const std::vector<Pin*>& sinks, std::size_t valid_sinks) -> bool
{
  if (sinks.empty()) {
    return true;
  }
  ++_counters->total_sink_domains;
  auto context = ClockDistribution::prepare(ClockDistributionInput{
      .design = _design,
      .clock = _clock,
      .wrapper = _wrapper,
      .clock_index = _clock_index,
      .sink_domain = sink_domain,
      .sinks = sinks,
      .valid_sinks = valid_sinks,
      .root_buffer_types = _config->get_buffer_types(),
      .status_recorder = &_status_recorder,
  });
  if (!context.has_value()) {
    Topology::resetClockTopology(*_design, *_clock);
    return false;
  }
  _sink_domain_contexts.push_back(std::move(*context));
  return true;
}

auto ClockSynthesisRun::formClockTopology(std::size_t valid_sinks) -> bool
{
  if (!Topology::formClock(ClockTopologyInput{
          .config = _config,
          .design = _design,
          .wrapper = _wrapper,
          .fast_sta = _fast_sta,
          .clock = _clock,
          .clock_index = _clock_index,
          .clock_layout = &_per_clock_layout,
          .summary = _summary,
          .status_recorder = &_status_recorder,
          .characterization_library = _characterization_library,
          .valid_sinks = valid_sinks,
          .sink_domains = &_sink_domain_contexts,
      })) {
    return false;
  }
  ClockLayoutBuilder::merge(*_clock_layout, _per_clock_layout);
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
  _per_clock_layout.ensureClock(_clock->get_clock_name(), _clock->get_clock_net_name(), _clock_index);

  const auto synthesis_frontier = ClockTreeRealization::deriveSynthesisFrontier(*_clock, _config->get_max_fanout());
  if (synthesis_frontier.hasTracedTopology() && !_design->rebuildClockDAG()) {
    _status_recorder.appendNoDomain(*_clock, DomainStatus::kFailed, _clock->get_loads().size(), _clock->get_loads().size(),
                                    _design->get_clock_dag().get_status());
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }
  Topology::resetClockTopology(*_design, *_clock);

  const auto [clock_source, clock_source_net] = ensureClockSource();
  if (clock_source == nullptr) {
    _status_recorder.appendNoDomain(*_clock, DomainStatus::kSkipped, 0U, 0U, "clock source is null");
    CTSLOG.warn(Loc::current(), "Synthesis: skip clock \"", _clock->get_clock_name(), "\" because clock source is null.");
    return ClockSynthesisSummary{.success = false, .skipped = true};
  }
  if (clock_source_net == nullptr) {
    _status_recorder.appendNoDomain(*_clock, DomainStatus::kFailed, 0U, 0U, "clock source net is null");
    CTSLOG.warn(Loc::current(), "Synthesis: clock \"", _clock->get_clock_name(), "\" failed because the clock source net is null.");
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }

  const auto terminal_partition = ClockDistribution::partitionSinkDomains(*_clock);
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
    _status_recorder.appendNoDomain(*_clock, DomainStatus::kSkipped, 0U, 0U, "no valid sinks");
    CTSLOG.warn(Loc::current(), "Synthesis: skip clock \"", _clock->get_clock_name(), "\" because no valid sinks are available.");
    return ClockSynthesisSummary{.success = false, .skipped = true};
  }
  ClockLayoutBuilder::appendSinkInsts(_per_clock_layout, *_clock, _clock_index, terminal_partition.macro_sinks, SinkDomainKind::kHardMacro);
  ClockLayoutBuilder::appendSinkInsts(_per_clock_layout, *_clock, _clock_index, terminal_partition.regular_sinks, SinkDomainKind::kRegular);

  if (synthesis_frontier.isFullyCoveredTracedTopology()) {
    if (!_design->rebuildClockDAG()) {
      _status_recorder.appendNoDomain(*_clock, DomainStatus::kFailed, valid_sinks, valid_sinks, _design->get_clock_dag().get_status());
      return ClockSynthesisSummary{.success = false, .skipped = false};
    }
    if (!terminal_partition.macro_sinks.empty()) {
      ++_counters->total_sink_domains;
      _status_recorder.append(*_clock, DomainStatus::kFinished, SinkDomainKind::kHardMacro, valid_sinks, terminal_partition.macro_sinks.size(),
                              "traced_input_fully_covered");
    }
    if (!terminal_partition.regular_sinks.empty()) {
      ++_counters->total_sink_domains;
      _status_recorder.append(*_clock, DomainStatus::kFinished, SinkDomainKind::kRegular, valid_sinks, terminal_partition.regular_sinks.size(),
                              "traced_input_fully_covered");
    }
    ClockLayoutBuilder::merge(*_clock_layout, _per_clock_layout);
    return ClockSynthesisSummary{.success = true, .skipped = false};
  }

  // Only uncovered terminal loads are synthesis sinks; top-level traced inputs are
  // boundary pins of the region's first stages and must not enter a sink domain.
  const auto frontier_partition = ClockDistribution::partitionSinkDomains(synthesis_frontier.uncovered_terminal_loads);
  if (frontier_partition.valid_sink_count == 0U) {
    _status_recorder.appendNoDomain(*_clock, DomainStatus::kFailed, valid_sinks, 0U, "synthesis frontier has no valid loads");
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }

  _sink_domain_contexts.reserve(2U);
  if (!prepareSinkDomain(SinkDomainKind::kHardMacro, frontier_partition.macro_sinks, valid_sinks)) {
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }
  if (!prepareSinkDomain(SinkDomainKind::kRegular, frontier_partition.regular_sinks, valid_sinks)) {
    return ClockSynthesisSummary{.success = false, .skipped = false};
  }
  return ClockSynthesisSummary{.success = formClockTopology(valid_sinks), .skipped = false};
}

namespace {

// The naming an inserted distribution region carries. Gates keep the historical `_icg_N`
// form so existing benchmark outputs stay byte-identical; the other boundary stages name
// themselves.
// A stage that belongs to a clock tree itself. Everything else -- a clock gate, an IO pad,
// a clock mux -- is a boundary that starts its own distribution region.
auto IsTreeStage(ClockPropagationKind kind) -> bool
{
  return kind == ClockPropagationKind::kBuffer || kind == ClockPropagationKind::kInverter;
}

auto RegionSuffix(ClockPropagationKind kind, std::size_t index) -> std::string
{
  switch (kind) {
    case ClockPropagationKind::kClockMux:
      return "_mux_" + std::to_string(index);
    case ClockPropagationKind::kIoPad:
      return "_pad_" + std::to_string(index);
    case ClockPropagationKind::kClockGate:
    case ClockPropagationKind::kBuffer:
    case ClockPropagationKind::kInverter:
      break;
  }
  return "_icg_" + std::to_string(index);
}

}  // namespace

auto ClockSynthesisRun::synthesizeBoundaryRegions() -> bool
{
  // Every traced stage that is not itself a clock-tree element starts a distribution
  // region downstream of it: a clock gate, an IO pad, or a clock mux. The sinks behind
  // such a stage need their own tree rooted at the stage's output, because that output is
  // a new root of the clock, not an existing tree that already drives them.
  std::vector<ClockPropagationArc> region_arcs;
  for (const auto& arc : _clock->get_propagation_arcs()) {
    if (arc.kind == ClockPropagationKind::kClockGate || arc.kind == ClockPropagationKind::kIoPad || arc.kind == ClockPropagationKind::kClockMux) {
      region_arcs.push_back(arc);
    }
  }
  if (region_arcs.empty()) {
    return true;
  }
  if (!_design->get_clock_dag().is_valid() && !_design->rebuildClockDAG()) {
    CTSLOG.warn(Loc::current(), "Synthesis: cannot order boundary regions: ", _design->get_clock_dag().get_status());
    return false;
  }
  std::ranges::sort(region_arcs, {}, [](const ClockPropagationArc& arc) -> const std::string& { return arc.inst->get_name(); });

  std::unordered_map<int, std::size_t> region_index_by_kind;
  for (const auto& stage : region_arcs) {
    const auto stage_index = region_index_by_kind[static_cast<int>(stage.kind)]++;
    auto* source_net = stage.output_pin == nullptr ? nullptr : stage.output_pin->get_net();
    if (source_net == nullptr) {
      CTSLOG.warn(Loc::current(), "Synthesis: clock stage \"", stage.inst->get_name(), "\" has no output clock net.");
      return false;
    }

    Clock region(_clock->get_clock_name(), _clock->get_clock_net_name());
    region.set_synthesis_region_suffix(RegionSuffix(stage.kind, stage_index));
    region.set_clock_period_ns(_clock->get_clock_period_ns());
    region.set_clock_period_source(_clock->get_clock_period_source());
    region.set_clock_source(stage.output_pin);
    region.set_clock_source_net(source_net);

    std::deque<Net*> pending_nets = {source_net};
    std::unordered_set<Net*> visited_nets;
    std::unordered_set<Pin*> visited_loads;
    std::vector<Pin*> region_loads;
    while (!pending_nets.empty()) {
      auto* net = pending_nets.front();
      pending_nets.pop_front();
      if (net == nullptr || !visited_nets.insert(net).second) {
        continue;
      }
      if (net != source_net) {
        region.add_net(net);
      }
      for (auto* load : net->get_loads()) {
        const auto next = propagation_by_input.find(load);
        const bool crosses_traced_tree_stage
            = next != propagation_by_input.end() && IsTreeStage(next->second.kind) && next->second.origin == ClockPropagationOrigin::kTracedInput;
        if (!crosses_traced_tree_stage) {
          // A region distributes up to the next boundary stage; that stage's own region
          // continues from there. Walking through it would re-drive its input net and
          // detach the stage's own propagation arc from the clock's nets. A synthesized
          // stage is not crossed either: a previous build already distributed the sinks
          // behind it, so the region keeps its loads and defers to the built topology.
          if (load != nullptr && visited_loads.insert(load).second) {
            region_loads.push_back(load);
          }
          continue;
        }
        if (const auto status = region.addPropagationArc(*next); !status.ok()) {
          CTSLOG.warn(Loc::current(), "Synthesis: region topology is invalid for \"", stage.inst->get_name(), "\": ", status.message, ".");
          return false;
        }
        pending_nets.push_back(next->output_pin->get_net());
      }
    }
    if (region.get_loads().empty() || ClockDistribution::partitionSinkDomains(region).valid_sink_count == 0U) {
      // A stage whose output only feeds further stages distributes to no sink of its own.
      continue;
    }

    ClockLayout region_layout;
    region_layout.set_design_dbu_per_um(_clock_layout->get_design_dbu_per_um());
    ClockSynthesisCounters region_counters;
    ClockSynthesisRun region_run(ClockSynthesisRunInput{
        .config = _config,
        .design = _design,
        .wrapper = _wrapper,
        .fast_sta = _fast_sta,
        .clock = &region,
        .clock_index = _clock_index,
        .clock_layout = &region_layout,
        .summary = _summary,
        .counters = &region_counters,
        .characterization_library = _characterization_library,
    });
    const auto region_result = region_run.runClockTree();
    if (!region_result.success && !region_result.skipped) {
      CTSLOG.warn(Loc::current(), "Synthesis: downstream region of clock stage \"", stage.inst->get_name(), "\" failed.");
      return false;
    }
    return true;
  };

  ClockLayoutProjection::Merger layout_merger(*_clock_layout);
  const auto publish_region = [&](Region& pending) -> bool {
    if (pending.run == nullptr) {
      return true;
    }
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
    for (auto* net : region.get_nets()) {
      _clock->add_net(net);
    }
    for (auto& layout_clock : pending.layout.get_clocks()) {
      std::erase_if(layout_clock.insts, [](const auto& inst) { return inst.role == LayoutInstRole::kClockLoad; });
    }
    layout_merger.merge(std::move(pending.layout));
    _counters->total_sink_domains += pending.counters.total_sink_domains;
    return true;
  };

  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  std::size_t processed = 0U;
  while (!ready.empty()) {
    std::vector<std::unique_ptr<Region>> wave;
    wave.reserve(ready.size());
    for (const auto index : ready) {
      auto region = std::make_unique<Region>(_clock->get_clock_name(), _clock->get_clock_net_name());
      region->index = index;
      if (!prepare_region(region_arcs[index], *region)) {
        return false;
      }
      wave.push_back(std::move(region));
    }
    const auto concurrent_roots = std::exchange(_concurrent_roots, std::span<const std::function<void()>>{});
    const auto build_region = [&](Region& region) {
      region.builds.reserve(region.requests.size());
      for (auto& request : region.requests) {
        request.concise = region_arcs.size() > 1U;
        request.defer_connections = true;
        region.builds.push_back(_clock_tree_builder->buildForNet(request));
      }
    };
    if (workers > 1 && wave.size() + concurrent_roots.size() > 1U) {
#pragma omp parallel for schedule(dynamic) num_threads(workers) if (!omp_in_parallel())
      for (std::ptrdiff_t i = 0; i < std::ssize(wave) + std::ssize(concurrent_roots); ++i) {
        if (i < std::ssize(concurrent_roots)) {
          concurrent_roots[i]();
        } else {
          auto& region = *wave[i - std::ssize(concurrent_roots)];
          try {
            build_region(region);
          } catch (...) {
            region.error = std::current_exception();
          }
        }
      }
    } else {
      for (const auto& build : concurrent_roots) {
        build();
      }
      for (auto& region : wave) {
        build_region(*region);
      }
    }

    const bool first_wave = processed == 0U;
    ready.clear();
    for (auto& region : wave) {
      if (region->error) {
        std::rethrow_exception(region->error);
      }
      if (!publish_region(*region)) {
        return false;
      }
      const auto ancestor = parent[region->index];
      if (ancestor != no_parent && --remaining_children[ancestor] == 0U) {
        ready.push_back(ancestor);
      }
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

}  // namespace

auto CommitSynthesisCandidate(DataManager& data_manager, std::unique_ptr<Design> design, ClockLayout clock_layout, SynthesisTraceSummary summary,
                              DataManagerStatus& commit_status, ScopedFastStaContext* reusable_routes, OptimizationSummary* optimization,
                              bool reject_electrical_regression, ScopedFastStaContext* verified_timing) -> SynthesisTraceSummary
{
  summary.commit_status = "committed";
  commit_status = data_manager.commitSynthesis(std::move(design), std::move(clock_layout), summary);
  if (!commit_status.ok()) {
    summary.success = false;
    summary.outcome = SynthesisOutcome::kFailed;
    summary.failure_reason = commit_status.message;
    summary.commit_status = "rejected";
  }
  return summary;
}

auto Synthesis::run() -> SynthesisTraceSummary
{
  Monitor monitor;
  CTSLOG.info(Loc::current(), "Starting CTS synthesis...");
  CTSLOG.info(Loc::current(), "CTS cluster memory: stage=before_design_clone, rss_mib=", Utility::currentRssMb().value_or(0.0));
  auto local_design = CTSDM.cloneDesign();
  CTSLOG.info(Loc::current(), "CTS cluster memory: stage=design_clone, rss_mib=", Utility::currentRssMb().value_or(0.0));
  ClockLayout clock_layout;
  CharacterizationLibrary char_library;
  const auto& config = CTSDM.getConfig();
  auto& design = *local_design;
  auto& wrapper = CTSDM.getWrapper();
  auto& fast_sta = CTSDM.getFastSTA();
  clock_layout.reset();
  SynthesisTraceSummary summary;
  summary.domain_status.clear();
  auto clocks = design.get_clocks();
  const std::size_t total_clocks = clocks.size();
  std::size_t successful_clocks = 0U;
  std::size_t skipped_clocks = 0U;
  std::size_t failed_clocks = 0U;
  ClockSynthesisCounters synthesis_counters;
  ClockPlacementCache placement_cache;
  std::shared_ptr<const clustering::ClusterPhysicalFacts> physical_facts;

  struct IndependentRoot
  {
    std::vector<Pin*> sinks;
    ClockBuildRequest request;
    std::vector<ClockBuildResult> builds;
    std::unique_ptr<clustering::ClusterPreparation> preparation;
    std::unique_ptr<clustering::ClockTreeBuilder> builder;
    std::exception_ptr error;
  };
  std::vector<IndependentRoot> independent_roots(clocks.size());
  std::vector<std::size_t> build_order;
  std::mutex shared_preparation;
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (workers > 1 && !omp_in_parallel() && clocks.size() > 1U && wrapper.is_design_ready() && wrapper.queryDbUnit()) {
    // Only prebuild roots whose inputs belong exclusively to that clock.
    // Traced regions and shared nets still use the normal dependency order.
    std::unordered_map<const Net*, std::size_t> net_owner;
    for (std::size_t i = 0U; i < clocks.size(); ++i) {
      if (const auto* clock = clocks[i]) {
        const auto own = [&](const Net* net) {
          if (net != nullptr) {
            const auto [where, inserted] = net_owner.try_emplace(net, i);
            if (!inserted && where->second != i) {
              where->second = clocks.size();
            }
          }
        };
        own(clock->get_clock_source_net());
        if (const auto* source = clock->get_clock_source()) {
          own(source->get_net());
        }
        for (const auto* net : clock->get_nets()) {
          own(net);
        }
        for (const auto* load : clock->get_loads()) {
          if (load != nullptr) {
            own(load->get_net());
          }
        }
        for (const auto& arc : clock->get_propagation_arcs()) {
          for (const auto* pin : {arc.input_pin, arc.output_pin}) {
            if (pin != nullptr) {
              own(pin->get_net());
            }
          }
        }
      }
    }
    for (std::size_t i = 0U; i < clocks.size(); ++i) {
      const auto* clock = clocks[i];
      if (clock == nullptr || !clock->get_propagation_arcs().empty() || clock->get_clock_source() == nullptr) {
        continue;
      }
      auto* root = clock->get_clock_source_net();
      if (root == nullptr || root->get_driver() != clock->get_clock_source() || net_owner.at(root) != i || design.dont_touch_nets().contains(root->get_name())
          || wrapper.isPreexistingRoutedNet(root->get_name())) {
        continue;
      }
      const auto frontier = ClockNetlistOps::deriveSynthesisFrontier(*clock, config.get_max_fanout());
      const auto sinks = SinkClassifier::partitionClockSinks(frontier.uncovered_terminal_loads);
      if (sinks.valid_sink_count == 0U || frontier.isFullyCoveredTracedTopology() || SinkClassifier::partitionClockSinks(*clock).valid_sink_count == 0U) {
        continue;
      }
      auto group = sinks.macro_sinks;
      group.insert(group.end(), sinks.regular_sinks.begin(), sinks.regular_sinks.end());
      if (!std::ranges::all_of(group, [&](const auto* pin) { return pin != nullptr && pin->get_net() == root; })) {
        continue;
      }
      auto& pending = independent_roots[i];
      pending.sinks = std::move(group);
      pending.request = {
          .wrapper = &wrapper,
          .config = &config,
          .fast_sta = &fast_sta,
          .timing_context = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name()),
          .timing_owner = clock,
          .design = &design,
          .root_net = root,
          .sinks = pending.sinks,
          .name_prefix = ClockNetlistOps::makeSinkDomainPrefix(*clock, i, SinkDomainKind::kRegular) + clock->get_synthesis_region_suffix(),
          .defer_connections = true,
      };
      pending.preparation = std::unique_ptr<clustering::ClusterPreparation>(new clustering::ClusterPreparation{placement_cache, physical_facts, {}, {}, {}});
      pending.builder = std::make_unique<clustering::ClockTreeBuilder>(CTSDM.getTimingConstraints(), pending.preparation.get(), &shared_preparation);
      build_order.push_back(i);
    }
  }
  const auto build_root = [&](std::size_t index) {
    auto& pending = independent_roots[index];
    try {
      pending.builds.push_back(pending.builder->buildForNet(pending.request));
    } catch (...) {
      pending.error = std::current_exception();
    }
  };
  const auto region_owner = std::ranges::find_if(clocks, [](const Clock* clock) {
    return clock != nullptr && std::ranges::any_of(clock->get_propagation_arcs(), [](const auto& arc) { return !IsTreeStage(arc.kind); });
  });
  // Each deferred input scope shares the same logic graph. Compute its
  // finite directed checks once on the outer team before any region job
  // can enter the serial nested-OpenMP fallback. Keep single-clock queries
  // lazy so a disconnected boundary continues to skip logic propagation.
  std::vector<FastStaClockPathCapture> boundary_paths;
  if (region_owner != clocks.end() && clocks.size() > 1U && !omp_in_parallel()) {
    std::vector<FastStaContextId> contexts;
    for (const auto* clock : clocks) {
      if (!clock) {
        break;
      }
      const auto id = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
      if (!id) {
        break;
      }
      contexts.push_back(*id);
      boundary_paths.push_back({.clock_name = clock->get_clock_name(), .limits = {}});
    }
    Monitor paths_monitor;
    if (contexts.size() != clocks.size() || !fast_sta.collectSharedClockPathLimits(contexts, boundary_paths)) {
      boundary_paths.clear();
    } else {
      CTSLOG.info(Loc::current(), "CTS shared boundary paths: clocks=", boundary_paths.size(), ", wall_s=", paths_monitor.getElapsedSeconds(),
                  ", cpu_s=", paths_monitor.getCPUSeconds());
    }
  }
  std::vector<std::function<void()>> concurrent_roots;
  constexpr std::size_t parallel_root_load_threshold = 1024U;
  const auto is_large_root = [&](std::size_t index) { return independent_roots[index].sinks.size() >= parallel_root_load_threshold; };
  const auto first_wave_root = std::ranges::upper_bound(build_order, static_cast<std::size_t>(region_owner - clocks.begin()));
  if (first_wave_root != build_order.end()) {
    for (auto root = first_wave_root; root != build_order.end(); ++root) {
      if (is_large_root(*root)) {
        build_root(*root);
      } else {
        concurrent_roots.emplace_back([&, index = *root] { build_root(index); });
      }
    }
  } else if (build_order.size() > 1U) {
    std::vector<std::size_t> small_roots;
    for (const auto index : build_order) {
      if (is_large_root(index)) {
        build_root(index);
      } else {
        small_roots.push_back(index);
      }
    }
    CTSLOG.info(Loc::current(), "CTS independent clock roots: jobs=", small_roots.size(), ", workers=", small_roots.size() > 1U ? workers : 1);
#pragma omp parallel for schedule(dynamic) num_threads(workers) if (!omp_in_parallel() && workers > 1 && small_roots.size() > 1U)
    for (std::ptrdiff_t job = 0; job < std::ssize(small_roots); ++job) {
      build_root(small_roots[job]);
    }
  }

  for (std::size_t clock_index = 0; clock_index < clocks.size(); ++clock_index) {
    auto* clock = clocks.at(clock_index);
    if (clock == nullptr) {
      ++skipped_clocks;
      summary.domain_status.push_back(SynthesisTraceStatusRecord{
          .clock_name = {},
          .clock_net_name = {},
          .status = "skipped",
          .sink_domain = "none",
          .valid_sink_count = 0U,
          .sink_domain_sink_count = 0U,
          .detail = "clock pointer is null",
      });
      continue;
    }

    const auto sink_partition = ClockDistribution::partitionSinkDomains(*clock);
    if (sink_partition.valid_sink_count > 0U && wrapper.is_design_ready()) {
      const auto dbu_per_um = wrapper.queryDbUnit();
      if (!dbu_per_um.has_value()) {
        CTSLOG.warn(Loc::current(), "Synthesis: clock \"", clock->get_clock_name(), "\" failed because DBU-per-micron is unavailable.");
        ++failed_clocks;
        summary.domain_status.push_back(SynthesisTraceStatusRecord{
            .clock_name = clock->get_clock_name(),
            .clock_net_name = clock->get_clock_net_name(),
            .status = "failed",
            .sink_domain = "none",
            .valid_sink_count = sink_partition.valid_sink_count,
            .sink_domain_sink_count = 0U,
            .detail = "dbu_per_um_unavailable",
        });
        continue;
      }
      clock_layout.set_design_dbu_per_um(*dbu_per_um);
    }

    ClockSynthesisRun clock_synthesis(ClockSynthesisRunInput{
        .config = &config,
        .design = &design,
        .wrapper = &wrapper,
        .fast_sta = &fast_sta,
        .clock = clock,
        .clock_index = clock_index,
        .clock_layout = &clock_layout,
        .summary = &summary,
        .counters = &synthesis_counters,
        .characterization_library = &char_library,
    });
    const auto clock_summary = clock_synthesis.run();
    if (clock_summary.success) {
      ++successful_clocks;
    } else if (clock_summary.skipped) {
      ++skipped_clocks;
    } else {
      ++failed_clocks;
    }
  }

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
  clock_layout.markSynthesisComplete(summary.success);
  if (summary.success) {
    balanceGatedBranches(CTSDM, local_design, clock_layout);
  }
  const auto synthesized_object_counts = CountSynthesizedObjects(*local_design);
  summary.inserted_inst_count = synthesized_object_counts.insts;
  summary.inserted_net_count = synthesized_object_counts.nets;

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
    summary = CommitSynthesisCandidate(CTSDM, std::move(local_design), std::move(clock_layout), std::move(summary), commit_status);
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
                {"Selected HTree Levels", ToLogTableCell(summary.selected_htree_level_count)},
                {"Selected HTree Depth", ToLogTableCell(summary.selected_htree_depth)},
                {"Inserted Instances", ToLogTableCell(summary.inserted_inst_count)},
                {"Inserted Nets", ToLogTableCell(summary.inserted_net_count)},
                {"Inserted HTree Buffers", ToLogTableCell(summary.htree_inserted_buffer_count)},
                {"Inserted HTree Nets", ToLogTableCell(summary.htree_inserted_net_count)},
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

}  // namespace icts
