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
 * @file FastSTAClockPropagation.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Propagate four-state clock timing through real nets and buffer arcs.
 */

#include "FastSTAClockPropagation.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <deque>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <optional>
#include <queue>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTADmpCeff.hh"
#include "FastSTADriverResponseMemo.hh"
#include "FastSTAEvents.hh"
#include "FastSTATiming.hh"
#include "FastSTATimingLookup.hh"
#include "TimingConstraints.hh"
#include "liberty_model/FastSTACondition.hh"
#include "liberty_model/FastSTALibertyModel.hh"

namespace icts {
namespace fast_sta {

namespace {

auto findBufferInputNode(const FastStaContext& context, const FastStaNode& output_node) -> FastStaNodeId
{
  if (output_node.instName().empty()) {
    return kInvalidFastStaNodeId;
  }
  if (const auto indexed = context.buffer_input_node_id_by_inst.find(output_node.instName()); indexed != context.buffer_input_node_id_by_inst.end()) {
    if (indexed->second < context.nodes.size()) {
      const auto& input_node = context.nodes.at(indexed->second);
      if (input_node.kind == FastStaNodeKind::kBufferInput && input_node.instName() == output_node.instName()) {
        return indexed->second;
      }
    }
  }
  return kInvalidFastStaNodeId;
}

auto updateClockPoint(FastStaTimingPoint& target, const FastStaTimingPoint& candidate, bool early) -> bool
{
  if (!candidate.valid) {
    return false;
  }
  if (!target.valid || (early ? candidate.arrival_ns < target.arrival_ns : candidate.arrival_ns > target.arrival_ns)) {
    target = candidate;
    return true;
  }
  return false;
}

auto updateWorstSlewPoint(FastStaClockSlewStates<FastStaClockWorstWaveform>& states, std::size_t analysis, std::size_t source, std::size_t local,
                          const FastStaTimingPoint& candidate) -> bool
{
  if (!candidate.valid) {
    return false;
  }
  if (states.empty()) {
    states.resize(2U);
  }
  auto& target = states.at(analysis).at(source).at(local);
  if (!target.valid || candidate.slew_ns > target.slew_ns || (candidate.slew_ns == target.slew_ns && candidate.arrival_ns > target.arrival_ns)) {
    target = {candidate.arrival_ns, candidate.slew_ns, candidate.driver_input_slew_ns, candidate.clock, candidate.launch_clock_transition, candidate.valid};
    return true;
  }
  return false;
}

auto sameClockWaveform(const FastStaClockWorstWaveform& left, const FastStaTimingPoint& right) -> bool
{
  return left.valid && right.valid && left.arrival_ns == right.arrival_ns && left.slew_ns == right.slew_ns && left.clock == right.clock;
}

auto selectScalarTiming(const std::array<FastStaTimingPoint, 2U>& early, const std::array<FastStaTimingPoint, 2U>& late) -> FastStaTimingPoint
{
  if (late.at(0U).valid) {
    return late.at(0U);
  }
  if (late.at(1U).valid) {
    return late.at(1U);
  }
  if (early.at(0U).valid) {
    return early.at(0U);
  }
  return early.at(1U);
}

auto sourceLatency(const FastStaContext& context, const FastStaNode& node, bool early, FastStaTransition transition) -> double
{
  const auto clock_name = node.side().clock_name.empty() ? context.clock_name : node.side().clock_name;
  const auto* declaration = FastStaConstraints::clock(context, clock_name);
  if (declaration == nullptr) {
    return 0.0;
  }
  const auto analysis = early ? 0U : 1U;
  const auto edge = transition == FastStaTransition::kRise ? 0U : 1U;
  return declaration->source_latency_ns.at(analysis).at(edge);
}

auto deratedDelay(const FastStaContext& context, std::size_t analysis, std::size_t edge, double nominal, bool clock_path) -> double
{
  const auto& factors = clock_path ? context.constraints.clock_path_derate : context.constraints.data_path_derate;
  const auto factor = factors.at(analysis).at(edge);
  return factor == 1.0 ? nominal : nominal + (factor - 1.0) * std::abs(nominal);
}

auto findBufferOutputNodes(const FastStaContext& context, FastStaNodeId input_node_id, const FastStaNode& input_node) -> FastStaClockOutputIds
{
  FastStaClockOutputIds outputs;
  if (const auto direct = context.clock_cell_output_by_input.find(input_node_id); direct != context.clock_cell_output_by_input.end()) {
    for (const auto output_id : direct->second) {
      if (!std::ranges::binary_search(context.clock_source_node_ids, output_id) && output_id < context.nodes.size()) {
        const auto& output_node = context.nodes.at(output_id);
        if (output_node.kind == FastStaNodeKind::kBufferOutput && output_node.instName() == input_node.instName()) {
          outputs.push_back(output_id);
        }
      }
    }
  }
  if (!outputs.empty()) {
    return outputs;
  }
  if (const auto indexed = context.buffer_output_node_id_by_inst.find(input_node.instName()); indexed != context.buffer_output_node_id_by_inst.end()) {
    if (std::ranges::binary_search(context.clock_source_node_ids, indexed->second)) {
      return outputs;
    }
    if (indexed->second < context.nodes.size()) {
      const auto& output_node = context.nodes.at(indexed->second);
      if (output_node.kind == FastStaNodeKind::kBufferOutput && output_node.instName() == input_node.instName()) {
        outputs.push_back(indexed->second);
      }
    }
  }
  return outputs;
}

auto propagateBufferOutput(FastStaContext& context, FastStaNodeId output_node_id, FastStaNet& net, const FastStaDriverResponseMemo::Frame* response_memo)
    -> void
{
  if (output_node_id >= context.nodes.size()) {
    return;
  }
  auto& output_node = context.nodes.at(output_node_id);
  if (output_node.kind != FastStaNodeKind::kBufferOutput) {
    return;
  }
  output_node.editSide().clock_worst_slew_timing.clear();
  net.editClockState().clock_worst_slew_driver_timing.clear();

  std::vector<FastStaClockCellArc> input_arcs;
  if (const auto mapped = context.clock_cell_inputs_by_output.find(output_node_id); mapped != context.clock_cell_inputs_by_output.end()) {
    input_arcs = mapped->second;
  }
  if (input_arcs.empty()) {
    const auto input_node_id = findBufferInputNode(context, output_node);
    if (input_node_id == kInvalidFastStaNodeId || input_node_id >= context.nodes.size()) {
      return;
    }
    input_arcs.push_back(FastStaClockCellArc{
        .input_node_id = input_node_id,
        .from_port = output_node.side().clock_from_port,
        .to_port = output_node.side().clock_to_port,
        .edge_triggered = output_node.clock_edge_triggered,
        .trigger_transition = output_node.clock_trigger_transition,
    });
  }

  const auto liberty_iter = context.liberty_cell_by_master.find(output_node.cellMaster());
  if (liberty_iter == context.liberty_cell_by_master.end()) {
    output_node.setClockTiming({});
    return;
  }

  const auto& liberty_cell = liberty_iter->second;
  const bool all_inputs_inactive = std::ranges::all_of(input_arcs, [&](const auto& entry) -> bool {
    return entry.input_node_id >= context.nodes.size() || context.nodes.at(entry.input_node_id).clock_inactive;
  });
  const auto lookup = FastStaConstraints::caseLookup(context, output_node.instName());
  const bool three_state_disabled
      = !output_node.threeStateFunction().empty() && FastStaCondition::evaluate(output_node.threeStateFunction(), lookup) == FastStaLogicValue::kOne;
  if (all_inputs_inactive || three_state_disabled
      || (liberty_cell.clock_gate.has_value()
          && FastStaConstraints::gateActive(context, output_node.instName(), *liberty_cell.clock_gate) == FastStaLogicValue::kZero)) {
    output_node.clock_inactive = true;
    output_node.setClockTiming({});
    output_node.editSide().early_timing = {};
    output_node.editSide().late_timing = {};
    output_node.editSide().clock_early_timing = {};
    output_node.editSide().clock_late_timing = {};
    return;
  }
  output_node.clock_inactive = false;
  if (liberty_cell.timing_arc.delay_tables.empty() || liberty_cell.timing_arc.slew_tables.empty()) {
    output_node.setClockTiming({});
    return;
  }

  output_node.editSide().early_timing = {};
  output_node.editSide().late_timing = {};
  output_node.editSide().clock_early_timing = {};
  output_node.editSide().clock_late_timing = {};
  net.editClockState().driver_timing_by_state.assign(2U, {});
  net.editClockState().clock_driver_timing_by_state = {};
  bool any_clock_arc = false;
  bool gate_blocked = false;
  for (const auto& cell_arc : input_arcs) {
    if (cell_arc.input_node_id >= context.nodes.size()) {
      continue;
    }
    const auto& input_node = context.nodes.at(cell_arc.input_node_id);
    if (input_node.clock_inactive) {
      continue;
    }
    std::vector<std::pair<std::size_t, const FastStaLibertyArc*>> clock_arcs;
    if (liberty_cell.timing_arcs.empty()) {
      clock_arcs.emplace_back(0U, &liberty_cell.timing_arc);
    } else {
      bool filtered_by_case = false;
      bool can_rise = false;
      bool can_fall = false;
      const auto& from = cell_arc.from_port.empty() ? liberty_cell.input_port : cell_arc.from_port;
      const auto& to = cell_arc.to_port.empty() ? liberty_cell.output_port : cell_arc.to_port;
      // A flop output is a function of its state, never of its clock pin.
      if (!cell_arc.edge_triggered && !output_node.logicFunction().empty() && !liberty_cell.clock_gate.has_value()
          && FastStaCondition::isSensitized(output_node.logicFunction(), from, lookup) == FastStaLogicValue::kZero) {
        continue;
      }
      const auto selection = SelectArcIndexes(liberty_cell, [&](const auto& arc) -> bool {
        if (arc.edge_triggered != cell_arc.edge_triggered || arc.from_port != from || arc.to_port != to
            || (arc.edge_triggered && arc.trigger_transition != cell_arc.trigger_transition)) {
          return false;
        }
        if (FastStaCondition::evaluate(arc.when, lookup) == FastStaLogicValue::kZero) {
          filtered_by_case = true;
          return false;
        }
        can_rise |= !arc.fall_only;
        can_fall |= !arc.rise_only;
        return true;
      });
      // A periodic clock needs both edges. A disabled ICG can still have a
      // conditional combinational_fall arc for its final transition to low.
      if (liberty_cell.clock_gate.has_value() && filtered_by_case && (!can_rise || !can_fall)) {
        gate_blocked = true;
        continue;
      }
      for (const auto arc_index : selection.indexes) {
        clock_arcs.emplace_back(arc_index, &liberty_cell.timing_arcs.at(arc_index));
      }
    }
    if (clock_arcs.empty()) {
      continue;
    }
    any_clock_arc = true;
    for (const auto& [arc_index, arc_ptr] : clock_arcs) {
      const auto& arc = *arc_ptr;
      for (const auto input_transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
        if (arc.edge_triggered && input_transition != arc.trigger_transition) {
          continue;
        }
        const auto input_index = input_transition == FastStaTransition::kRise ? 0U : 1U;
        std::array<FastStaTransition, 2U> output_transitions{input_transition, input_transition};
        auto output_count = 1U;
        if (arc.edge_triggered || (!arc.negative_unate && !arc.positive_unate)) {
          output_transitions = {FastStaTransition::kRise, FastStaTransition::kFall};
          output_count = 2U;
        } else if (arc.negative_unate) {
          output_transitions.front() = input_transition == FastStaTransition::kRise ? FastStaTransition::kFall : FastStaTransition::kRise;
        }
        for (std::size_t output_index = 0U; output_index < output_count; ++output_index) {
          const auto output_transition = output_transitions.at(output_index);
          const auto transition_index = output_transition == FastStaTransition::kRise ? 0U : 1U;
          const auto make_driver_candidate
              = [&](std::size_t analysis_index, std::size_t source_index, const FastStaTimingPoint& input_timing, FastStaTimingPoint& out_candidate,
                    FastStaDmpDriverResult& out_driver, std::size_t& out_target_source_index) -> bool {
            if (!input_timing.valid) {
              return false;
            }
            const auto& pi = net.driverPi(analysis_index, transition_index);
            out_driver = response_memo != nullptr
                             ? response_memo->calculate(output_node_id, liberty_cell, arc_index, pi, output_transition, input_timing.slew_ns)
                             : FastStaDmpCeff::calcDriverTiming(liberty_cell, arc, pi, output_transition, input_timing.slew_ns);
            if (!out_driver.valid) {
              return false;
            }
            out_candidate = input_timing;
            out_target_source_index = source_index;
            if (!output_node.side().clock_name.empty() && output_node.side().clock_name != input_timing.clockName()) {
              out_candidate.clock = context.timingClockName(output_node.side().clock_name);
              out_candidate.launch_clock_transition = output_transition;
              out_candidate.launch_node_id = FastStaPointIndexOf(output_node_id);
              out_candidate.launch_clock_node_id = FastStaPointIndexOf(output_node_id);
              out_target_source_index = transition_index;
            }
            out_candidate.arrival_ns += deratedDelay(context, analysis_index, transition_index, out_driver.gate_delay_ns, true);
            out_candidate.slew_ns = out_driver.driver_slew_ns;
            out_candidate.driver_arc_variant_index = FastStaPointIndexOf(arc_index);
            out_candidate.driver_input_slew_ns = input_timing.slew_ns;
            out_candidate.stage_input_node_id = FastStaPointIndexOf(cell_arc.input_node_id);
            return true;
          };
          for (const auto early : {true, false}) {
            const auto analysis_index = early ? 0U : 1U;
            const auto& matrix = early ? input_node.side().clock_early_timing : input_node.side().clock_late_timing;
            const bool has_matrix_state = matrix.at(0U).at(input_index).valid || matrix.at(1U).at(input_index).valid;
            const auto record_worst = [&](std::size_t source_index, const FastStaTimingPoint& candidate, const FastStaDmpDriverResult& driver) -> void {
              if (output_node.domain == FastStaNodeDomain::kClock
                  && updateWorstSlewPoint(output_node.editSide().clock_worst_slew_timing, analysis_index, source_index, transition_index, candidate)
                  && net.domain == FastStaNetDomain::kClock) {
                auto& responses = net.editClockState().clock_worst_slew_driver_timing;
                if (responses.empty()) {
                  responses.resize(2U);
                }
                responses.at(analysis_index).at(source_index).at(transition_index) = driver;
              }
            };
            const auto propagate_source = [&](std::size_t source_index, const FastStaTimingPoint& input_timing) -> void {
              FastStaTimingPoint candidate;
              FastStaDmpDriverResult driver;
              std::size_t target_source_index = source_index;
              if (!make_driver_candidate(analysis_index, source_index, input_timing, candidate, driver, target_source_index)) {
                return;
              }
              auto& matrix_target
                  = (early ? output_node.editSide().clock_early_timing : output_node.editSide().clock_late_timing).at(target_source_index).at(transition_index);
              if (updateClockPoint(matrix_target, candidate, early)) {
                net.editClockState().clock_driver_timing_by_state.at(analysis_index).at(target_source_index).at(transition_index) = driver;
              }
              auto& aggregate_target
                  = early ? output_node.editSide().early_timing.at(transition_index) : output_node.editSide().late_timing.at(transition_index);
              if (updateClockPoint(aggregate_target, candidate, early)) {
                net.editClockState().driver_timing_by_state.at(analysis_index).at(transition_index) = driver;
              }
              record_worst(target_source_index, candidate, driver);
            };
            if (has_matrix_state) {
              for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
                propagate_source(source_index, matrix.at(source_index).at(input_index));
              }
            } else {
              const auto& scalar_timing = early ? input_node.side().early_timing.at(input_index) : input_node.side().late_timing.at(input_index);
              if (scalar_timing.valid) {
                const auto source_index = scalar_timing.launch_clock_transition == FastStaTransition::kRise ? 0U : 1U;
                propagate_source(source_index, scalar_timing);
              }
            }
            if (input_node.side().clock_worst_slew_timing.empty() || output_node.domain != FastStaNodeDomain::kClock) {
              continue;
            }
            for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
              const auto& worst_input = input_node.side().clock_worst_slew_timing.at(analysis_index).at(source_index).at(input_index);
              if (sameClockWaveform(worst_input, matrix.at(source_index).at(input_index))) {
                continue;
              }
              FastStaTimingPoint candidate;
              FastStaDmpDriverResult driver;
              std::size_t target_source_index = source_index;
              if (make_driver_candidate(analysis_index, source_index, worst_input.waveform(), candidate, driver, target_source_index)) {
                record_worst(target_source_index, candidate, driver);
              }
            }
          }
        }
      }
    }
  }
  if (!any_clock_arc) {
    if (gate_blocked) {
      output_node.clock_inactive = true;
    }
    output_node.setClockTiming({});
    output_node.editSide().early_timing = {};
    output_node.editSide().late_timing = {};
    output_node.editSide().clock_early_timing = {};
    output_node.editSide().clock_late_timing = {};
    return;
  }
  output_node.setClockTiming(selectScalarTiming(output_node.side().early_timing.values(), output_node.side().late_timing.values()));
}

auto propagateNetLoads(FastStaContext& context, FastStaNet& net, std::vector<FastStaNodeId>& ready_nodes, bool clock_only,
                       const FastStaDriverResponseMemo::Frame* response_memo) -> void
{
  if (net.driver_node_id >= context.nodes.size()) {
    return;
  }

  const auto& driver_node = context.nodes.at(net.driver_node_id);
  for (std::size_t load_index = 0U; load_index < context.netLoads(net).size(); ++load_index) {
    const auto load_node_id = context.netLoads(net)[load_index];
    if (load_node_id >= context.nodes.size()) {
      continue;
    }
    if (std::ranges::binary_search(context.clock_source_node_ids, load_node_id)) {
      continue;
    }
    if (clock_only && context.nodes.at(load_node_id).domain != FastStaNodeDomain::kClock) {
      continue;
    }
    const auto* load_cell = FindLoadLibertyCell(context, load_node_id);
    if (load_cell == nullptr) {
      const auto receiver = context.clock_receiver_liberty_by_master.find(context.nodes.at(load_node_id).cellMaster());
      if (receiver != context.clock_receiver_liberty_by_master.end())
        load_cell = &receiver->second;
    }
    auto& load_node = context.nodes.at(load_node_id);
    load_node.clock_inactive = driver_node.clock_inactive;
    load_node.editSide().clock_worst_slew_timing.clear();
    if (load_node.clock_inactive) {
      ready_nodes.push_back(load_node_id);
      continue;
    }
    load_node.editSide().early_timing = {};
    load_node.editSide().late_timing = {};
    load_node.editSide().clock_early_timing = {};
    load_node.editSide().clock_late_timing = {};
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto transition_index = transition == FastStaTransition::kRise ? 0U : 1U;
      const auto eval_load_timing = [&](std::size_t analysis_index, const FastStaTimingPoint& driver_timing, const FastStaDmpDriverResult* driver,
                                        FastStaTimingPoint& out_timing) -> bool {
        if (!driver_timing.valid) {
          return false;
        }
        auto load_timing = FastStaDmpLoadResult{.valid = true, .wire_delay_ns = 0.0, .load_slew_ns = driver_timing.slew_ns};
        if (!net.parasitic().rc_nodes.empty()) {
          const auto rc_node_id = load_index < net.loadRcNodes().size() ? net.loadRcNodes().at(load_index) : kInvalidFastStaRcNodeId;
          const auto elmore_delay_ns = FindRcTerminalElmore(net.parasitic(), rc_node_id, analysis_index, transition_index);
          if (driver_node.kind == FastStaNodeKind::kSource) {
            load_timing = FastStaDmpCeff::calcInputPortDelaySlew(driver_timing.slew_ns, elmore_delay_ns, transition, load_cell);
          } else if (driver == nullptr || !driver->valid) {
            return false;
          } else if (response_memo != nullptr) {
            load_timing = response_memo->calculateLoad(net.driver_node_id, load_node_id, *driver, elmore_delay_ns, load_cell);
          } else {
            load_timing = FastStaDmpCeff::calcLoadDelaySlew(*driver, elmore_delay_ns, load_cell);
          }
        }
        if (!load_timing.valid) {
          return false;
        }
        out_timing = driver_timing;
        out_timing.arrival_ns += deratedDelay(context, analysis_index, transition_index, load_timing.wire_delay_ns, true);
        out_timing.slew_ns = std::max(0.0, load_timing.load_slew_ns);
        out_timing.stage_input_node_id = FastStaPointIndexOf(net.driver_node_id);
        return true;
      };
      for (const auto early : {true, false}) {
        const auto analysis_index = early ? 0U : 1U;
        const auto& matrix = early ? driver_node.side().clock_early_timing : driver_node.side().clock_late_timing;
        const bool has_matrix_state = matrix.at(0U).at(transition_index).valid || matrix.at(1U).at(transition_index).valid;
        const auto& driver_responses = net.clockState().clock_driver_timing_by_state.values().at(analysis_index);
        const auto propagate_load_state = [&](std::size_t source_index, const FastStaTimingPoint& driver_timing, bool use_scalar_driver) -> void {
          const auto* response = &driver_responses.at(source_index).at(transition_index);
          if (!response->valid && use_scalar_driver && net.clockState().driver_timing_by_state.size() == 2U) {
            response = &net.clockState().driver_timing_by_state.at(analysis_index).at(transition_index);
          }
          FastStaTimingPoint timing;
          if (!eval_load_timing(analysis_index, driver_timing, response, timing)) {
            return;
          }
          auto& matrix_target
              = (early ? load_node.editSide().clock_early_timing : load_node.editSide().clock_late_timing).at(source_index).at(transition_index);
          updateClockPoint(matrix_target, timing, early);
          auto& aggregate_target = early ? load_node.editSide().early_timing.at(transition_index) : load_node.editSide().late_timing.at(transition_index);
          updateClockPoint(aggregate_target, timing, early);
          if (load_node.domain == FastStaNodeDomain::kClock) {
            updateWorstSlewPoint(load_node.editSide().clock_worst_slew_timing, analysis_index, source_index, transition_index, timing);
          }
        };
        if (has_matrix_state) {
          for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
            propagate_load_state(source_index, matrix.at(source_index).at(transition_index), false);
          }
        } else {
          const auto& driver_timing = early ? driver_node.side().early_timing.at(transition_index) : driver_node.side().late_timing.at(transition_index);
          if (driver_timing.valid) {
            const auto source_index = driver_timing.launch_clock_transition == FastStaTransition::kRise ? 0U : 1U;
            propagate_load_state(source_index, driver_timing, true);
          }
        }
        if (load_node.domain != FastStaNodeDomain::kClock || driver_node.side().clock_worst_slew_timing.empty()) {
          continue;
        }
        for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
          const auto& worst_driver = driver_node.side().clock_worst_slew_timing.at(analysis_index).at(source_index).at(transition_index);
          const auto* response = net.clockState().clock_worst_slew_driver_timing.empty()
                                     ? nullptr
                                     : &net.clockState().clock_worst_slew_driver_timing.at(analysis_index).at(source_index).at(transition_index);
          if (sameClockWaveform(worst_driver, matrix.at(source_index).at(transition_index))
              && (driver_node.kind == FastStaNodeKind::kSource
                  || (response != nullptr && *response == driver_responses.at(source_index).at(transition_index)))) {
            continue;
          }
          FastStaTimingPoint timing;
          if (eval_load_timing(analysis_index, worst_driver.waveform(), response, timing)) {
            updateWorstSlewPoint(load_node.editSide().clock_worst_slew_timing, analysis_index, source_index, transition_index, timing);
          }
        }
      }
    }
    load_node.setClockTiming(selectScalarTiming(load_node.side().early_timing.values(), load_node.side().late_timing.values()));
    if (load_node.clockTiming().valid) {
      ready_nodes.push_back(load_node_id);
    }
  }
}

}  // namespace

auto ResetTiming(FastStaContext& context) -> void
{
  context.logic_tags_valid = false;
  context.logic_tags_by_node.clear();
  for (auto& node : context.nodes) {
    const auto& previous = node.side();
    if (previous.clock_scalar_timing.hasValue() || previous.early_timing.hasValue() || previous.late_timing.hasValue() || previous.clock_early_timing.hasValue()
        || previous.clock_late_timing.hasValue() || !previous.clock_worst_slew_timing.empty()) {
      auto& side = node.editSide();
      side.clock_scalar_timing = {};
      side.early_timing = {};
      side.late_timing = {};
      side.clock_early_timing = {};
      side.clock_late_timing = {};
      side.clock_worst_slew_timing = {};
    }
  }
  for (auto& net : context.nets) {
    net.resetDriverTiming();
  }
}

auto ResetTiming(FastStaContext& context, const FastStaDirtyRegion& dirty_region) -> void
{
  for (const auto node_id : dirty_region.node_ids) {
    if (node_id < context.nodes.size()) {
      auto& node = context.nodes.at(node_id);
      if (node.hasSide()) {
        auto& side = node.editSide();
        side.clock_scalar_timing = {};
        side.early_timing = {};
        side.late_timing = {};
        side.clock_early_timing = {};
        side.clock_late_timing = {};
        side.clock_worst_slew_timing = {};
      }
    }
  }
  for (const auto net_id : dirty_region.net_ids) {
    if (net_id < context.nets.size()) {
      auto& net = context.nets.at(net_id);
      net.resetDriverTiming();
    }
  }
}

auto HasCompleteSinkTiming(const FastStaContext& context) -> bool
{
  const auto check_sink = [](const FastStaNode& node) -> bool {
    return node.domain != FastStaNodeDomain::kClock || node.kind != FastStaNodeKind::kSink || node.clockTiming().valid || node.clock_inactive;
  };
  if (context.owner_clock_scope_available) {
    for (const auto node_id : context.owned_clock_sink_node_ids) {
      if (node_id >= context.nodes.size() || !check_sink(context.nodes.at(node_id))) {
        return false;
      }
    }
  } else if (!std::ranges::all_of(context.nodes, check_sink)) {
    return false;
  }
  // No eligible endpoint is a complete empty analysis, not a missing model.
  // Any active physical clock node must nevertheless have propagated timing.
  const auto check_clock_node = [](const FastStaNode& node) -> bool {
    const auto valid
        = [](const auto& point) -> bool { return point.valid && std::isfinite(point.arrival_ns) && std::isfinite(point.slew_ns) && point.slew_ns >= 0.0; };
    const auto has_sparse_local = [&](const auto& matrix, const auto& fallback) -> bool {
      for (std::size_t local_index = 0U; local_index < 2U; ++local_index) {
        if (valid(matrix.at(0U).at(local_index)) || valid(matrix.at(1U).at(local_index))) {
          continue;
        }
        if (matrix.at(0U).at(local_index).valid || matrix.at(1U).at(local_index).valid || !valid(fallback.at(local_index))) {
          return false;
        }
      }
      return true;
    };
    return node.domain != FastStaNodeDomain::kClock || node.clock_inactive
           || (valid(node.clockTiming()) && has_sparse_local(node.side().clock_early_timing, node.side().early_timing.values())
               && has_sparse_local(node.side().clock_late_timing, node.side().late_timing.values()));
  };
  return std::ranges::all_of(context.nodes, check_clock_node);
}

auto HasTimingPropagationState(const FastStaContext& context) -> bool
{
  if (!context.logicGraph().arcs.empty() || !context.logicGraph().launches.empty() || !context.logicGraph().checks.empty()) {
    return true;
  }
  for (const auto& node : context.nodes) {
    if (node.domain == FastStaNodeDomain::kLogic) {
      return true;
    }
  }
  for (const auto& net : context.nets) {
    if (net.domain == FastStaNetDomain::kLogic) {
      return true;
    }
  }
  return false;
}

namespace {

auto applyClockView(const FastStaContext& context, FastStaNodeId node_id, FastStaNode& node) -> void
{
  if (node.domain != FastStaNodeDomain::kClock || node.clock_inactive || FastStaConstraints::isPropagated(context, node.side().clock_name)) {
    return;
  }
  const auto apply_point = [&](bool early, auto& point) -> void {
    if (!point.valid) {
      return;
    }
    point.arrival_ns = sourceLatency(context, node, early, point.launch_clock_transition);
    point.slew_ns = context.root_input_slew_ns;
    for (const auto& constraint : context.constraints.clock_transitions) {
      if ((early ? constraint.min : constraint.max) && FastStaConstraints::transitionMatches(constraint.transition, point.launch_clock_transition)
          && std::ranges::any_of(constraint.clocks,
                                 [&](const auto& object) -> bool { return FastStaConstraints::matches(context, object, node_id, point.clockName()); })) {
        point.slew_ns = constraint.value_ns;
      }
    }
  };
  for (const auto early : {true, false}) {
    auto& states = early ? node.editSide().early_timing : node.editSide().late_timing;
    for (std::size_t edge = 0U; edge < states.size(); ++edge) {
      apply_point(early, states.at(edge));
    }
    auto& matrix = early ? node.editSide().clock_early_timing : node.editSide().clock_late_timing;
    for (std::size_t source = 0U; source < matrix.size(); ++source) {
      for (auto& point : matrix.at(source)) {
        apply_point(early, point);
      }
    }
    if (!node.side().clock_worst_slew_timing.empty()) {
      for (auto& row : node.editSide().clock_worst_slew_timing.at(early ? 0U : 1U)) {
        for (auto& point : row) {
          apply_point(early, point);
        }
      }
    }
  }
  node.setClockTiming(selectScalarTiming(node.side().early_timing.values(), node.side().late_timing.values()));
}

}  // namespace

namespace {

auto propagateSerialBufferInput(FastStaContext& context, FastStaNodeId node_id, FastStaNode& node, std::vector<FastStaNodeId>& pending,
                                const FastStaDriverResponseMemo::Frame* response_memo) -> void
{
  for (const auto output_node_id : findBufferOutputNodes(context, node_id, node)) {
    if (output_node_id >= context.nodes.size()) {
      continue;
    }
    auto& output_node = context.nodes.at(output_node_id);
    if (!output_node.output_net_ids.empty() && output_node.output_net_ids.front() < context.nets.size()) {
      propagateBufferOutput(context, output_node_id, context.nets.at(output_node.output_net_ids.front()), response_memo);
    } else {
      output_node.setClockTiming(node.clockTiming());
      output_node.editSide().early_timing = node.side().early_timing;
      output_node.editSide().late_timing = node.side().late_timing;
      output_node.editSide().clock_early_timing = node.side().clock_early_timing;
      output_node.editSide().clock_late_timing = node.side().clock_late_timing;
      output_node.editSide().clock_worst_slew_timing = node.side().clock_worst_slew_timing;
    }
    if (output_node.clockTiming().valid || output_node.clock_inactive) {
      pending.push_back(output_node_id);
    }
  }
}

auto propagateReadyQueueSerial(FastStaContext& context, std::vector<FastStaNodeId> pending, bool clock_only,
                               const FastStaDriverResponseMemo::Frame* response_memo) -> void
{
  for (std::size_t index = 0U; index < pending.size(); ++index) {
    const auto node_id = pending.at(index);
    if (node_id >= context.nodes.size()) {
      continue;
    }
    auto& node = context.nodes.at(node_id);
    if (node.domain != FastStaNodeDomain::kClock) {
      continue;
    }
    applyClockView(context, node_id, node);
    if (node.kind == FastStaNodeKind::kBufferInput) {
      propagateSerialBufferInput(context, node_id, node, pending, response_memo);
      continue;
    }
    for (const auto net_id : node.output_net_ids) {
      if (net_id < context.nets.size() && (!clock_only || context.nets.at(net_id).domain == FastStaNetDomain::kClock)) {
        propagateNetLoads(context, context.nets.at(net_id), pending, clock_only, response_memo);
      }
    }
  }
}

auto propagateParallelBufferInput(FastStaContext& context, FastStaNodeId node_id, const FastStaDriverResponseMemo::Frame* response_memo,
                                  std::vector<FastStaNodeId>& node_ready, FastStaNodeId& deferred_multi_output) -> void
{
  auto& node = context.nodes.at(node_id);
  for (const auto output_node_id : findBufferOutputNodes(context, node_id, node)) {
    if (output_node_id >= context.nodes.size()) {
      continue;
    }
    const auto multi = context.clock_cell_inputs_by_output.find(output_node_id);
    if (multi != context.clock_cell_inputs_by_output.end() && multi->second.size() > 1U) {
      deferred_multi_output = output_node_id;
      continue;
    }
    auto& output_node = context.nodes.at(output_node_id);
    if (!output_node.output_net_ids.empty() && output_node.output_net_ids.front() < context.nets.size()) {
      propagateBufferOutput(context, output_node_id, context.nets.at(output_node.output_net_ids.front()), response_memo);
    } else {
      output_node.setClockTiming(node.clockTiming());
      output_node.editSide().early_timing = node.side().early_timing;
      output_node.editSide().late_timing = node.side().late_timing;
      output_node.editSide().clock_early_timing = node.side().clock_early_timing;
      output_node.editSide().clock_late_timing = node.side().clock_late_timing;
      output_node.editSide().clock_worst_slew_timing = node.side().clock_worst_slew_timing;
    }
    if (output_node.clockTiming().valid || output_node.clock_inactive) {
      node_ready.push_back(output_node_id);
    }
  }
}

auto propagateReadyQueueParallelNode(FastStaContext& context, FastStaNodeId node_id, bool clock_only, const FastStaDriverResponseMemo::Frame* response_memo,
                                     std::vector<FastStaNodeId>& node_ready, FastStaNodeId& deferred_multi_output) -> void
{
  if (node_id >= context.nodes.size()) {
    return;
  }
  auto& node = context.nodes.at(node_id);
  if (clock_only && node.domain != FastStaNodeDomain::kClock) {
    return;
  }
  applyClockView(context, node_id, node);
  if (node.kind == FastStaNodeKind::kBufferInput) {
    propagateParallelBufferInput(context, node_id, response_memo, node_ready, deferred_multi_output);
    return;
  }
  for (const auto net_id : node.output_net_ids) {
    if (net_id < context.nets.size() && (!clock_only || context.nets.at(net_id).domain == FastStaNetDomain::kClock)) {
      propagateNetLoads(context, context.nets.at(net_id), node_ready, clock_only, response_memo);
    }
  }
}

auto propagateReadyQueueParallelBatch(FastStaContext& context, std::vector<FastStaNodeId>& current_nodes, bool clock_only,
                                      const FastStaDriverResponseMemo::Frame* response_memo) -> void
{
  std::ranges::sort(current_nodes);
  current_nodes.erase(std::ranges::unique(current_nodes).begin(), current_nodes.end());

  std::vector<FastStaNodeId> parallel_nodes;
  std::vector<FastStaNodeId> serial_collision_nodes;
  const bool candidate_parallel = omp_in_parallel() == 0 && current_nodes.size() >= 128U && context.worker_count > 1U;
  if (candidate_parallel) {
    parallel_nodes.reserve(current_nodes.size());
    std::unordered_set<FastStaNodeId> claimed_targets;
    std::unordered_set<FastStaNetId> claimed_nets;
    claimed_targets.reserve(current_nodes.size() * 2U);
    claimed_nets.reserve(current_nodes.size());
    for (const auto node_id : current_nodes) {
      if (node_id >= context.nodes.size()) {
        continue;
      }
      const auto& node = context.nodes.at(node_id);
      if (clock_only && node.domain != FastStaNodeDomain::kClock) {
        continue;
      }
      bool collides = !claimed_targets.insert(node_id).second;
      if (!collides && node.kind == FastStaNodeKind::kBufferInput) {
        for (const auto output_node_id : findBufferOutputNodes(context, node_id, node)) {
          if (output_node_id >= context.nodes.size()) {
            continue;
          }
          const auto multi = context.clock_cell_inputs_by_output.find(output_node_id);
          if (multi != context.clock_cell_inputs_by_output.end() && multi->second.size() > 1U) {
            continue;
          }
          if (!claimed_targets.insert(output_node_id).second) {
            collides = true;
            break;
          }
          const auto& output_node = context.nodes.at(output_node_id);
          if (!output_node.output_net_ids.empty() && output_node.output_net_ids.front() < context.nets.size()
              && !claimed_nets.insert(output_node.output_net_ids.front()).second) {
            collides = true;
            break;
          }
        }
      } else if (!collides) {
        for (const auto net_id : node.output_net_ids) {
          if (net_id >= context.nets.size() || (clock_only && context.nets.at(net_id).domain != FastStaNetDomain::kClock)) {
            continue;
          }
          if (!claimed_nets.insert(net_id).second) {
            collides = true;
            break;
          }
          for (const auto load_id : context.netLoads(context.nets.at(net_id))) {
            if (!claimed_targets.insert(load_id).second) {
              collides = true;
              break;
            }
          }
          if (collides) {
            break;
          }
        }
      }
      if (collides) {
        serial_collision_nodes.push_back(node_id);
      } else {
        parallel_nodes.push_back(node_id);
      }
    }
  } else {
    parallel_nodes = std::move(current_nodes);
  }

  std::vector<std::vector<FastStaNodeId>> next_nodes(parallel_nodes.size());
  std::vector<FastStaNodeId> deferred_multi_outputs(parallel_nodes.size(), kInvalidFastStaNodeId);
  std::exception_ptr worker_exception;
#pragma omp parallel for schedule(static) \
    num_threads(static_cast<int>(context.worker_count)) if (candidate_parallel && parallel_nodes.size() >= 128U)
  for (auto index = std::ptrdiff_t{0}; index < std::ssize(parallel_nodes); ++index) {
    try {
      propagateReadyQueueParallelNode(context, parallel_nodes.at(static_cast<std::size_t>(index)), clock_only, response_memo,
                                      next_nodes.at(static_cast<std::size_t>(index)), deferred_multi_outputs.at(static_cast<std::size_t>(index)));
    } catch (...) {
#pragma omp critical
      if (!worker_exception) {
        worker_exception = std::current_exception();
      }
    }
  }
  if (worker_exception) {
    std::rethrow_exception(worker_exception);
  }
  current_nodes.clear();
  for (auto& node_ready : next_nodes) {
    current_nodes.insert(current_nodes.end(), std::make_move_iterator(node_ready.begin()), std::make_move_iterator(node_ready.end()));
  }
  for (const auto node_id : serial_collision_nodes) {
    FastStaNodeId deferred_output = kInvalidFastStaNodeId;
    propagateReadyQueueParallelNode(context, node_id, clock_only, response_memo, current_nodes, deferred_output);
    if (deferred_output != kInvalidFastStaNodeId) {
      deferred_multi_outputs.push_back(deferred_output);
    }
  }
  std::ranges::sort(deferred_multi_outputs);
  deferred_multi_outputs.erase(std::ranges::unique(deferred_multi_outputs).begin(), deferred_multi_outputs.end());
  for (const auto output_node_id : deferred_multi_outputs) {
    if (output_node_id >= context.nodes.size()) {
      continue;
    }
    auto& output_node = context.nodes.at(output_node_id);
    if (!output_node.output_net_ids.empty() && output_node.output_net_ids.front() < context.nets.size()) {
      propagateBufferOutput(context, output_node_id, context.nets.at(output_node.output_net_ids.front()), response_memo);
    }
    if (output_node.clockTiming().valid || output_node.clock_inactive) {
      current_nodes.push_back(output_node_id);
    }
  }
  std::ranges::sort(current_nodes);
  current_nodes.erase(std::ranges::unique(current_nodes).begin(), current_nodes.end());
}

}  // namespace

auto PropagateReadyQueue(FastStaContext& context, std::queue<FastStaNodeId>& ready_nodes, bool clock_only) -> void
{
  std::optional<FastStaDriverResponseMemo::Frame> response_memo;
  const bool live_clock_topology = context.live_pins != nullptr || (clock_only && context.wrapper != nullptr && context.propagate_all_clocks);
  if (context.driver_response_memo != nullptr && !live_clock_topology) {
    response_memo = context.driver_response_memo->prepare(context.liberty_cell_by_master, &context.clock_receiver_liberty_by_master);
  }
  const auto* response_memo_ptr = response_memo.has_value() ? &*response_memo : nullptr;
  std::vector<FastStaNodeId> pending;
  while (!ready_nodes.empty()) {
    pending.push_back(ready_nodes.front());
    ready_nodes.pop();
  }
  std::ranges::sort(pending);
  pending.erase(std::ranges::unique(pending).begin(), pending.end());
  if (context.worker_count <= 1U || context.has_reconvergent_clock_cells) {
    propagateReadyQueueSerial(context, std::move(pending), clock_only, response_memo_ptr);
    return;
  }
  while (!pending.empty()) {
    propagateReadyQueueParallelBatch(context, pending, clock_only, response_memo_ptr);
  }
}

namespace {

struct DirtyClockProjectionState
{
  std::vector<unsigned char> changed;
  std::deque<FastStaNodeId> descendants;
  std::vector<FastStaNodeId> starts;
  std::vector<FastStaPointIndex> old_to_new;
  std::vector<FastStaPointIndex> new_to_old;
  std::queue<FastStaNodeId> ready;
};

auto sameClockReduction(const FastStaContext& context, const FastStaContext& previous, const FastStaNet& net, const FastStaNet& prior) -> bool
{
  if (net.reuse_clock_reduction || net.clockState().parasitic == prior.clockState().parasitic) {
    return true;
  }
  const auto& a = net.parasitic();
  const auto& b = prior.parasitic();
  if (!a.valid || !b.valid || a.driverPiByTiming() != b.driverPiByTiming() || net.load_cap_pf != prior.load_cap_pf
      || net.loadRcNodes().size() != prior.loadRcNodes().size()) {
    return false;
  }
  const auto loads = context.netLoads(net);
  const auto prior_loads = previous.netLoads(prior);
  if (loads.size() != prior_loads.size() || loads.size() != net.loadRcNodes().size()
      || context.nodes[net.driver_node_id].name() != previous.nodes[prior.driver_node_id].name()) {
    return false;
  }
  for (std::size_t index = 0U; index < loads.size(); ++index) {
    if (context.nodes[loads[index]].name() != previous.nodes[prior_loads[index]].name()) {
      return false;
    }
    const auto current_rc = net.loadRcNodes()[index];
    const auto prior_rc = prior.loadRcNodes()[index];
    if (current_rc >= a.rc_nodes.size() || prior_rc >= b.rc_nodes.size()
        || a.rc_nodes[current_rc].details().elmore_delay_ns_by_timing != b.rc_nodes[prior_rc].details().elmore_delay_ns_by_timing) {
      return false;
    }
  }
  return true;
}

auto remapTimingStates(auto& states, const auto& remap) -> void
{
  if (!states.hasValue()) {
    return;
  }
  for (std::size_t edge = 0U; edge < states.size(); ++edge) {
    if constexpr (requires { states.at(edge).at(0U); }) {
      for (auto& point : states.at(edge)) {
        remap(point);
      }
    } else {
      remap(states.at(edge));
    }
  }
}

auto validateDirtyClockProjection(const FastStaContext& context, const FastStaContext& previous, const std::unordered_set<std::string>& dirty_nets) -> bool
{
  if (!previous.clock_timing_valid || context.has_reconvergent_clock_cells || previous.has_reconvergent_clock_cells || context.clock_source_node_ids.empty()
      || context.constraints != previous.constraints || context.case_values != previous.case_values
      || !std::ranges::equal(context.clock_source_node_ids, previous.clock_source_node_ids,
                             [&](auto current, auto old) -> bool { return context.nodes[current].name() == previous.nodes[old].name(); })) {
    return false;
  }
  if (context.clock_source_node_ids.size() <= 1U) {
    return true;
  }
  std::vector<std::size_t> owner(context.nodes.size(), context.clock_scopes.size());
  for (std::size_t index = 0U; index < context.clock_scopes.size(); ++index) {
    for (const auto id : context.clock_scopes[index].owned_clock_node_ids) {
      if (owner[id] != context.clock_scopes.size() && owner[id] != index) {
        return false;
      }
      owner[id] = index;
    }
  }
  for (const auto& name : dirty_nets) {
    const auto id = context.findNetId(name);
    if (id >= context.nets.size()) {
      return false;
    }
    const auto& net = context.nets[id];
    const auto scope = owner[net.driver_node_id];
    if (scope == context.clock_scopes.size() || std::ranges::any_of(context.netLoads(net), [&](auto load) -> bool { return owner[load] != scope; })) {
      return false;
    }
  }
  return true;
}

auto collectDirtyClockChanges(FastStaContext& context, const FastStaContext& previous, const std::unordered_set<std::string>& dirty_nets,
                              DirtyClockProjectionState& state) -> void
{
  state.changed.resize(context.nodes.size());
  const auto mark = [&](FastStaNodeId id) -> void {
    if (state.changed[id] == 0U) {
      state.changed[id] = true;
      state.descendants.push_back(id);
    }
  };
  for (const auto& net : context.nets) {
    if (net.domain != FastStaNetDomain::kClock) {
      continue;
    }
    const auto old = previous.net_id_by_name.find(net.name());
    const bool reused = old != previous.net_id_by_name.end() && sameClockReduction(context, previous, net, previous.nets[old->second]);
    if (dirty_nets.contains(net.name()) || !reused) {
      mark(net.driver_node_id);
      state.starts.push_back(net.driver_node_id);
    }
  }
  for (const auto id : state.descendants) {
    const auto& node = context.nodes[id];
    if (node.kind == FastStaNodeKind::kBufferInput) {
      for (const auto output : findBufferOutputNodes(context, id, node)) {
        if (output < context.nodes.size()) {
          mark(output);
        }
      }
    }
    for (const auto net_id : node.output_net_ids) {
      for (const auto load : context.netLoads(context.nets[net_id])) {
        mark(load);
      }
    }
  }
}

auto completeDirtyClockState(FastStaContext& context, const FastStaContext& previous, DirtyClockProjectionState& state) -> bool
{
  state.old_to_new.assign(previous.nodes.size(), kInvalidFastStaPointIndex);
  state.new_to_old.assign(context.nodes.size(), kInvalidFastStaPointIndex);
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    const auto& node = context.nodes[id];
    const auto old = previous.findNodeId(node.name());
    if (old < previous.nodes.size()) {
      state.old_to_new[old] = FastStaPointIndexOf(id);
      state.new_to_old[id] = FastStaPointIndexOf(old);
    }
    if (state.changed[id] == 0U
        && (old >= previous.nodes.size() || node.domain != previous.nodes[old].domain || node.kind != previous.nodes[old].kind
            || node.cellMaster() != previous.nodes[old].cellMaster() || node.side().clock_name != previous.nodes[old].side().clock_name)) {
      return false;
    }
  }
  for (const auto id : state.starts) {
    const auto& node = context.nodes[id];
    if (node.kind == FastStaNodeKind::kSource) {
      state.ready.push(id);
      continue;
    }
    if (node.kind != FastStaNodeKind::kBufferOutput) {
      return false;
    }
    const auto input = findBufferInputNode(context, node);
    if (input >= context.nodes.size()) {
      return false;
    }
    if (state.changed[input] == 0U) {
      state.ready.push(input);
    }
  }
  return true;
}

auto restoreDirtyClockStates(auto& side, const auto& original, const auto& remap) -> void
{
  side.clock_scalar_timing = original.clock_scalar_timing;
  side.early_timing = original.early_timing;
  side.late_timing = original.late_timing;
  side.clock_early_timing = original.clock_early_timing;
  side.clock_late_timing = original.clock_late_timing;
  remapTimingStates(side.clock_scalar_timing, remap);
  remapTimingStates(side.early_timing, remap);
  remapTimingStates(side.late_timing, remap);
  remapTimingStates(side.clock_early_timing, remap);
  remapTimingStates(side.clock_late_timing, remap);
}

auto restorePackedDirtyClockTiming(FastStaContext& context, const FastStaContext& previous, const DirtyClockProjectionState& state, FastStaNode& node,
                                   const FastStaNode& old, const auto& remap) -> bool
{
  const auto slot = previous.retained_clock_terminal_slots.empty() ? kInvalidFastStaPointIndex
                                                                   : previous.retained_clock_terminal_slots[state.new_to_old[&node - context.nodes.data()]];
  if (slot == kInvalidFastStaPointIndex) {
    return false;
  }
  const auto& packed = previous.retained_clock_terminals[slot];
  const auto driver_id = previous.nets[old.incoming_net_id].driver_node_id;
  const auto& driver = previous.nodes[driver_id].side();
  auto& side = node.editSide();
  for (std::size_t wave_index = 0U; wave_index < packed.count; ++wave_index) {
    const auto& wave = packed.states[wave_index];
    const bool early = wave.matrix_slot < 4U;
    const std::size_t source = (wave.matrix_slot % 4U) / 2U;
    const std::size_t edge = wave.matrix_slot % 2U;
    auto point = (early ? driver.clock_early_timing : driver.clock_late_timing).at(source).at(edge);
    point.arrival_ns = wave.arrival_ns;
    point.slew_ns = wave.slew_ns;
    point.stage_input_node_id = FastStaPointIndexOf(driver_id);
    remap(point);
    (early ? side.clock_early_timing : side.clock_late_timing).at(source).at(edge) = point;
    updateClockPoint((early ? side.early_timing : side.late_timing).at(edge), point, early);
  }
  node.setClockTiming(selectScalarTiming(side.early_timing.values(), side.late_timing.values()));
  return true;
}

auto restoreDirtyClockTiming(FastStaContext& context, const FastStaContext& previous, const DirtyClockProjectionState& state) -> void
{
  const auto remap = [&](FastStaTimingPoint& point) -> void {
    for (auto* id : {&point.launch_node_id, &point.launch_clock_node_id, &point.stage_input_node_id}) {
      if (*id != kInvalidFastStaPointIndex) {
        *id = state.old_to_new[*id];
      }
    }
  };
  const auto workers = static_cast<int>(context.worker_count);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && context.nodes.size() >= 1024U && workers > 1)
  for (std::ptrdiff_t index = 0; index < std::ssize(context.nodes); ++index) {
    if (state.changed[index] != 0U) {
      continue;
    }
    auto& node = context.nodes[index];
    const auto& old = previous.nodes[state.new_to_old[index]];
    const auto& original = old.side();
    auto& side = node.editSide();
    node.clock_inactive = old.clock_inactive;
    side.clock_worst_slew_timing = original.clock_worst_slew_timing;
    if (restorePackedDirtyClockTiming(context, previous, state, node, old, remap)) {
      continue;
    }
    restoreDirtyClockStates(side, original, remap);
  }
}

auto finishDirtyClockProjection(FastStaContext& context, const FastStaContext& previous, const DirtyClockProjectionState& state,
                                std::vector<bool>* updated_scopes) -> void
{
  if (std::ranges::any_of(context.clock_source_node_ids, [&](auto id) -> bool { return state.changed[id] != 0U; })) {
    SeedClockSources(context);
  }
  auto ready = state.ready;
  PropagateReadyQueue(context, ready, true);
  if (updated_scopes == nullptr || context.clock_scopes.size() <= 1U || context.clock_scopes.size() != previous.clock_scopes.size()) {
    return;
  }
  updated_scopes->assign(context.clock_scopes.size(), true);
  for (std::size_t index = 0U; index < context.clock_scopes.size(); ++index) {
    const auto& scope = context.clock_scopes[index];
    const auto& prior = previous.clock_scopes[index];
    if (scope.clock_name != prior.clock_name || scope.clock_net_name != prior.clock_net_name || scope.clock_period_ns != prior.clock_period_ns
        || scope.owned_clock_node_ids.size() != prior.owned_clock_node_ids.size()) {
      continue;
    }
    const auto unaffected = [&](const auto& current_ids, const auto& prior_ids) -> bool {
      std::vector<FastStaNodeId> remapped;
      remapped.reserve(current_ids.size());
      for (const auto id : current_ids) {
        if (state.changed[id] != 0U) {
          return false;
        }
        remapped.push_back(state.new_to_old[id]);
      }
      std::ranges::sort(remapped);
      const auto duplicates = std::ranges::unique(remapped);
      remapped.erase(duplicates.begin(), duplicates.end());
      return std::ranges::equal(remapped, prior_ids);
    };
    (*updated_scopes)[index]
        = !unaffected(scope.owned_clock_node_ids, prior.owned_clock_node_ids) || !unaffected(scope.owned_clock_sink_node_ids, prior.owned_clock_sink_node_ids);
  }
}

}  // namespace

auto PropagateDirtyClockProjection(FastStaContext& context, const FastStaContext& previous, const std::unordered_set<std::string>& dirty_nets,
                                   std::vector<bool>* updated_scopes) -> bool
{
  if (!validateDirtyClockProjection(context, previous, dirty_nets)) {
    return false;
  }
  DirtyClockProjectionState state;
  collectDirtyClockChanges(context, previous, dirty_nets, state);
  if (!completeDirtyClockState(context, previous, state)) {
    return false;
  }
  context.timing_clock_names = previous.timing_clock_names;
  restoreDirtyClockTiming(context, previous, state);
  finishDirtyClockProjection(context, previous, state, updated_scopes);
  context.timing_summary = {.status = FastStaTimingStatus::kComplete};
  context.timing_summary.updated_clock_node_count = state.descendants.size();
  context.timing_summary.updated_clock_net_count = static_cast<std::size_t>(std::ranges::count_if(
      context.nets, [&](const auto& net) -> bool { return net.domain == FastStaNetDomain::kClock && state.changed[net.driver_node_id] != 0U; }));
  return true;
}

namespace {

auto packClockProjectionWaveform(const FastStaNode& node, const FastStaNode& driver, FastStaNodeId driver_id, bool early, FastStaClockTerminalTiming& packed,
                                 bool& compatible) -> std::array<FastStaTimingPoint, 2U>
{
  const auto& matrix = early ? node.side().clock_early_timing : node.side().clock_late_timing;
  const auto& driver_matrix = early ? driver.side().clock_early_timing : driver.side().clock_late_timing;
  std::array<FastStaTimingPoint, 2U> aggregate{};
  for (std::size_t source = 0U; source < 2U; ++source) {
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      const auto& point = matrix.at(source).at(edge);
      if (!point.valid) {
        continue;
      }
      auto predicted = driver_matrix.at(source).at(edge);
      predicted.stage_input_node_id = FastStaPointIndexOf(driver_id);
      predicted.arrival_ns = point.arrival_ns;
      predicted.slew_ns = point.slew_ns;
      if (predicted != point || packed.count == packed.states.size()) {
        compatible = false;
      } else {
        packed.states[packed.count++] = {point.arrival_ns, point.slew_ns, static_cast<std::uint8_t>((early ? 0U : 4U) + 2U * source + edge)};
        updateClockPoint(aggregate[edge], point, early);
      }
    }
  }
  return aggregate;
}

auto compactClockProjectionTerminal(FastStaContext& context, FastStaNodeId id) -> void
{
  auto& node = context.nodes[id];
  if (node.kind != FastStaNodeKind::kSink || node.domain != FastStaNodeDomain::kClock || !node.output_net_ids.empty() || node.clock_inactive
      || node.incoming_net_id >= context.nets.size()) {
    return;
  }
  const auto driver_id = context.nets[node.incoming_net_id].driver_node_id;
  const auto& driver = context.nodes[driver_id];
  if (driver.kind == FastStaNodeKind::kSink) {
    return;
  }
  const auto& old = node.side();
  FastStaClockTerminalTiming packed;
  bool compatible = true;
  for (const bool early : {true, false}) {
    const auto aggregate = packClockProjectionWaveform(node, driver, driver_id, early, packed, compatible);
    compatible &= aggregate == (early ? old.early_timing.values() : old.late_timing.values());
  }
  if (!compatible || packed.count == 0U || selectScalarTiming(old.early_timing.values(), old.late_timing.values()) != node.clockTiming()) {
    return;
  }
  context.retained_clock_terminal_slots[id] = FastStaPointIndexOf(context.retained_clock_terminals.size());
  context.retained_clock_terminals.push_back(std::move(packed));
  auto& side = node.editSide();
  side.clock_scalar_timing = {};
  side.early_timing = {};
  side.late_timing = {};
  side.clock_early_timing = {};
  side.clock_late_timing = {};
}

}  // namespace

auto CompactClockProjectionTiming(FastStaContext& context) -> void
{
  if (context.clock_source_node_ids.empty() || context.has_reconvergent_clock_cells) {
    return;
  }
  context.retained_clock_terminal_slots.assign(context.nodes.size(), kInvalidFastStaPointIndex);
  context.retained_clock_terminals.reserve(context.owned_clock_sink_node_ids.size());
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    compactClockProjectionTerminal(context, id);
  }
  // A changed driver is re-evaluated using its input point. Clean subtrees
  // retain their timing, so they never consume the old driver responses.
  for (auto& net : context.nets) {
    net.resetDriverTiming();
  }
}

auto SeedClockSources(FastStaContext& context) -> void
{
  for (const auto source_id : context.clock_source_node_ids) {
    auto& source = context.nodes.at(source_id);
    source.editSide().clock_early_timing = {};
    source.editSide().clock_late_timing = {};
    source.editSide().clock_worst_slew_timing.clear();
    source.setClockTiming(FastStaTimingPoint{.arrival_ns = 0.0, .slew_ns = std::max(0.0, context.root_input_slew_ns), .valid = true});
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto index = TransitionIndex(transition);
      for (const auto early : {true, false}) {
        auto seeded = source.clockTiming();
        seeded.clock = context.timingClockName(source.side().clock_name);
        seeded.launch_node_id = FastStaPointIndexOf(source_id);
        seeded.launch_clock_node_id = FastStaPointIndexOf(source_id);
        seeded.launch_clock_transition = transition;
        seeded.arrival_ns = sourceLatency(context, source, early, transition);
        for (const auto& slew : context.constraints.clock_transitions) {
          if ((early ? slew.min : slew.max) && FastStaConstraints::transitionMatches(slew.transition, transition)
              && std::ranges::any_of(
                  slew.clocks, [&](const auto& clock) -> bool { return FastStaConstraints::matches(context, clock, source_id, source.side().clock_name); })) {
            seeded.slew_ns = slew.value_ns;
          }
        }
        auto& aggregate = early ? source.editSide().early_timing.at(index) : source.editSide().late_timing.at(index);
        aggregate = seeded;
        auto& matrix_slot = early ? source.editSide().clock_early_timing.at(index).at(index) : source.editSide().clock_late_timing.at(index).at(index);
        matrix_slot = seeded;
        updateWorstSlewPoint(source.editSide().clock_worst_slew_timing, early ? 0U : 1U, index, index, seeded);
      }
    }
    source.setClockTiming(selectScalarTiming(source.side().early_timing.values(), source.side().late_timing.values()));
  }
}

}  // namespace fast_sta

namespace {

}  // namespace
}  // namespace icts
