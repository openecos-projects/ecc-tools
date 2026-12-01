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
 * @file Topology.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-01
 * @brief CTS topology formation entry for sink branches and source trunk.
 */

#include "synthesis/topology/Topology.hh"

#include <algorithm>
#include <string>
#include <vector>

#include "Logger.hh"
#include "config/Config.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "summary/StageSummary.hh"
#include "synthesis/realization/ClockTreeRealization.hh"
#include "synthesis/topology/buffer/BufferInsertion.hh"
#include "synthesis/topology/layout/ClockLayoutBuilder.hh"
#include "synthesis/trace/domain_status/DomainStatusRecorder.hh"

namespace icts {
namespace {

auto recordSynthesisBuild(SynthesisTraceSummary& summary, const Topology::Build& build) -> void
{
  summary.topology_level_count = std::max(summary.topology_level_count, build.summary.topology_level_count);
  if (build.summary.topology_depth.has_value()) {
    summary.topology_depth = std::max(summary.topology_depth, *build.summary.topology_depth);
  }
  summary.topology_inserted_buffer_count += build.summary.topology_inserted_buffer_count;
  summary.topology_inserted_net_count += build.summary.topology_inserted_net_count;
}

auto clearClockSynthesizedMembership(Design& design, Clock& clock) -> void
{
  ClockTreeRealization::restoreSynthesizedSubtreesToParentNets(clock);
  design.removeClockSynthesizedObjects(clock);
}

class ClockTopologySynthesis
{
 public:
  explicit ClockTopologySynthesis(const ClockTopologyInput& input)
      : _config(input.config),
        _design(input.design),
        _wrapper(input.wrapper),
        _fast_sta(input.fast_sta),
        _clock_timing_context(input.clock_timing_context),
        _clock(input.clock),
        _clock_index(input.clock_index),
        _clock_layout(input.clock_layout),
        _summary(input.summary),
        _status_recorder(input.status_recorder),
        _valid_sinks(input.valid_sinks),
        _net_sink_groups(input.net_sink_groups),
        _timing_owner(input.timing_owner),
        _build_shared_net(input.build_shared_net)
  {
  }

  auto synthesize() -> bool
  {
    const auto base_prefix
        = ClockTreeRealization::makeSinkDomainPrefix(*_clock, _clock_index, SinkDomainKind::kRegular) + _clock->get_synthesis_region_suffix();
    for (std::size_t group_index = 0U; group_index < _net_sink_groups.size(); ++group_index) {
      const auto prefix = _net_sink_groups.size() > 1U ? base_prefix + "_n" + std::to_string(group_index) : base_prefix;
      if (!buildAndCommitSharedNetDomain(_net_sink_groups[group_index], prefix)) {
        return false;
      }
    }
    return true;
  }

 private:
  auto buildAndCommitSharedNetDomain(const std::vector<Pin*>& group_sinks, const std::string& domain_prefix) -> bool
  {
    const auto sink_domain = SinkDomainKind::kRegular;
    auto* root_net = group_sinks.empty() || group_sinks.front() == nullptr ? nullptr : group_sinks.front()->get_net();
    if (root_net == nullptr || root_net->get_driver() == nullptr || _build_shared_net == nullptr || _timing_owner == nullptr) {
      _status_recorder->append(*_clock, DomainStatus::kFailed, sink_domain, _valid_sinks, group_sinks.size(), "shared-net domain unavailable");
      Topology::resetClockTopology(*_design, *_clock);
      return false;
    }
    if (_design->dont_touch_nets().contains(root_net->get_name())) {
      CTSLOG.info(Loc::current(), "Topology: preserve dont_touch clock net \"", root_net->get_name(), "\" on clock \"", _clock->get_clock_name(), "\".");
      _status_recorder->append(*_clock, DomainStatus::kFinished, sink_domain, _valid_sinks, group_sinks.size(), "dont_touch_net_preserved");
      return true;
    }
    if (_wrapper != nullptr && _wrapper->isPreexistingRoutedNet(root_net->get_name())) {
      const auto reason = "preexisting_routed_clock_net_unsupported:" + root_net->get_name();
      _status_recorder->append(*_clock, DomainStatus::kFailed, sink_domain, _valid_sinks, group_sinks.size(), reason);
      Topology::resetClockTopology(*_design, *_clock);
      return false;
    }

    topology::SourceNetSideEffectGuard root_net_side_effects(*root_net, root_net->get_driver(), {});
    auto build = _build_shared_net({
        .wrapper = _wrapper,
        .config = _config,
        .fast_sta = _fast_sta,
        .timing_context = _clock_timing_context,
        .timing_owner = _timing_owner,
        .root_net = root_net,
        .sinks = group_sinks,
        .name_prefix = domain_prefix,
    });
    std::string failure_reason;
    if (!build.summary.success || build.output.tree_output.root_input_pins.empty()) {
      failure_reason = build.summary.failure_reason.empty() ? "shared-net topology build has no root inputs" : build.summary.failure_reason;
    } else {
      topology::ReconnectExistingNet({
          .net = root_net,
          .driver = root_net->get_driver(),
          .sinks = build.output.tree_output.root_input_pins,
      });
      auto pending_clock_layout = ClockLayoutBuilder::makeMergeDomainLayout(*_clock, _clock_index, sink_domain, build);
      if (ClockTreeRealization::commitInsertedObjects({
              .design = _design,
              .clock = _clock,
              .inserted_insts = &build.output.inserted_insts,
              .inserted_pins = &build.output.inserted_pins,
              .inserted_nets = &build.output.inserted_nets,
              .propagation_arcs = &build.output.propagation_arcs,
          })) {
        ClockLayoutBuilder::merge(*_clock_layout, pending_clock_layout);
        recordSynthesisBuild(*_summary, build);
        _status_recorder->append(*_clock, DomainStatus::kFinished, sink_domain, _valid_sinks, group_sinks.size(), "unified_cluster");
        return true;
      }
      failure_reason = "failed to commit shared-net topology objects";
    }
    root_net_side_effects.restore();
    _status_recorder->append(*_clock, DomainStatus::kFailed, sink_domain, _valid_sinks, group_sinks.size(), failure_reason);
    CTSLOG.warn(Loc::current(), "Topology: clock \"", _clock->get_clock_name(), "\" unified cluster domain failed: ", failure_reason);
    Topology::resetClockTopology(*_design, *_clock);
    return false;
  }

  const Config* _config = nullptr;
  Design* _design = nullptr;
  Wrapper* _wrapper = nullptr;
  FastSTA* _fast_sta = nullptr;
  std::optional<std::size_t> _clock_timing_context;
  Clock* _clock = nullptr;
  std::size_t _clock_index = 0U;
  ClockLayout* _clock_layout = nullptr;
  SynthesisTraceSummary* _summary = nullptr;
  DomainStatusRecorder* _status_recorder = nullptr;
  std::size_t _valid_sinks = 0U;
  std::vector<std::vector<Pin*>> _net_sink_groups;
  const Clock* _timing_owner;
  decltype(ClockTopologyInput::build_shared_net) _build_shared_net;
};

}  // namespace

auto Topology::resetClockTopology(Design& design, Clock& clock) -> void
{
  clearClockSynthesizedMembership(design, clock);
}

auto Topology::formClock(const ClockTopologyInput& input) -> bool
{
  if (input.config == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology config is null.");
  }
  if (input.design == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology design is null.");
  }
  if (input.wrapper == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology wrapper is null.");
  }
  if (input.fast_sta == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology FastSTA is null.");
  }
  if (input.clock == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology clock is null.");
  }
  if (input.clock_layout == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology layout is null.");
  }
  if (input.summary == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology summary is null.");
  }
  if (input.status_recorder == nullptr) {
    CTSLOG.error(Loc::current(), "Topology: clock topology status recorder is null.");
  }

  ClockTopologySynthesis synthesis(input);
  return synthesis.synthesize();
}

}  // namespace icts
