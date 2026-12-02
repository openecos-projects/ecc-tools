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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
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
  if (output_node.inst_name.empty()) {
    return kInvalidFastStaNodeId;
  }
  if (const auto indexed = context.buffer_input_node_id_by_inst.find(output_node.inst_name); indexed != context.buffer_input_node_id_by_inst.end()) {
    if (indexed->second < context.nodes.size()) {
      const auto& input_node = context.nodes.at(indexed->second);
      if (input_node.kind == FastStaNodeKind::kBufferInput && input_node.inst_name == output_node.inst_name) {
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

auto updateWorstSlewPoint(FastStaClockSlewStates<FastStaTimingPoint>& states, std::size_t analysis, std::size_t source, std::size_t local,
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
    target = candidate;
    return true;
  }
  return false;
}

auto sameClockWaveform(const FastStaTimingPoint& left, const FastStaTimingPoint& right) -> bool
{
  return left.valid && right.valid && left.arrival_ns == right.arrival_ns && left.slew_ns == right.slew_ns && left.clock_name == right.clock_name;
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

auto findBufferOutputNode(const FastStaContext& context, FastStaNodeId input_node_id, const FastStaNode& input_node) -> FastStaNodeId
{
  if (const auto direct = context.clock_cell_output_by_input.find(input_node_id); direct != context.clock_cell_output_by_input.end()) {
    if (!std::ranges::binary_search(context.clock_source_node_ids, direct->second) && direct->second < context.nodes.size()) {
      const auto& output_node = context.nodes.at(direct->second);
      if (output_node.kind == FastStaNodeKind::kBufferOutput && output_node.inst_name == input_node.inst_name) {
        return direct->second;
      }
    }
  }
  if (const auto indexed = context.buffer_output_node_id_by_inst.find(input_node.inst_name); indexed != context.buffer_output_node_id_by_inst.end()) {
    if (std::ranges::binary_search(context.clock_source_node_ids, indexed->second)) {
      return kInvalidFastStaNodeId;
    }
    if (indexed->second < context.nodes.size()) {
      const auto& output_node = context.nodes.at(indexed->second);
      if (output_node.kind == FastStaNodeKind::kBufferOutput && output_node.inst_name == input_node.inst_name) {
        return indexed->second;
      }
    }
  }
  return kInvalidFastStaNodeId;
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
  output_node.clock_worst_slew_timing.clear();
  net.clock_worst_slew_driver_timing.clear();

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
        .from_port = output_node.clock_from_port,
        .to_port = output_node.clock_to_port,
        .edge_triggered = output_node.clock_edge_triggered,
        .trigger_transition = output_node.clock_trigger_transition,
    });
  }

  const auto liberty_iter = context.liberty_cell_by_master.find(output_node.cell_master);
  if (liberty_iter == context.liberty_cell_by_master.end()) {
    output_node.timing = {};
    return;
  }

  const auto& liberty_cell = liberty_iter->second;
  const bool all_inputs_inactive = std::ranges::all_of(input_arcs, [&](const auto& entry) -> bool {
    return entry.input_node_id >= context.nodes.size() || context.nodes.at(entry.input_node_id).clock_inactive;
  });
  const auto lookup = FastStaConstraints::caseLookup(context, output_node.inst_name);
  const bool three_state_disabled
      = !output_node.three_state_function.empty() && FastStaCondition::evaluate(output_node.three_state_function, lookup) == FastStaLogicValue::kOne;
  if (all_inputs_inactive || three_state_disabled
      || (liberty_cell.clock_gate.has_value()
          && FastStaConstraints::gateActive(context, output_node.inst_name, *liberty_cell.clock_gate) == FastStaLogicValue::kZero)) {
    output_node.clock_inactive = true;
    output_node.timing = {};
    output_node.early_timing = {};
    output_node.late_timing = {};
    output_node.clock_early_timing = {};
    output_node.clock_late_timing = {};
    return;
  }
  output_node.clock_inactive = false;
  if (liberty_cell.timing_arc.delay_tables.empty() || liberty_cell.timing_arc.slew_tables.empty()) {
    output_node.timing = {};
    return;
  }

  output_node.early_timing = {};
  output_node.late_timing = {};
  output_node.clock_early_timing = {};
  output_node.clock_late_timing = {};
  net.driver_timing_by_state.assign(2U, {});
  net.clock_driver_timing_by_state = {};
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
      if (!output_node.logic_function.empty() && !liberty_cell.clock_gate.has_value()
          && FastStaCondition::isSensitized(output_node.logic_function, from, lookup) == FastStaLogicValue::kZero) {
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
            const auto& pi = net.parasitic.driver_pi_by_timing.at(analysis_index).at(transition_index);
            out_driver = response_memo != nullptr
                             ? response_memo->calculate(output_node_id, liberty_cell, arc_index, pi, output_transition, input_timing.slew_ns)
                             : FastStaDmpCeff::calcDriverTiming(liberty_cell, arc, pi, output_transition, input_timing.slew_ns);
            if (!out_driver.valid) {
              return false;
            }
            out_candidate = input_timing;
            out_target_source_index = source_index;
            if (!output_node.clock_name.empty() && output_node.clock_name != input_timing.clock_name) {
              out_candidate.clock_name = output_node.clock_name;
              out_candidate.launch_clock_transition = output_transition;
              out_candidate.launch_node_id = output_node_id;
              out_candidate.launch_clock_node_id = output_node_id;
              out_target_source_index = transition_index;
              FastStaEvents::startPath(context, out_candidate, output_transition);
            }
            out_candidate.arrival_ns += out_driver.gate_delay_ns;
            out_candidate.slew_ns = out_driver.driver_slew_ns;
            out_candidate.driver_arc_variant_index = arc_index;
            out_candidate.driver_input_slew_ns = input_timing.slew_ns;
            out_candidate.stage_input_node_id = cell_arc.input_node_id;
            out_candidate.stage_input_transition = input_transition;
            out_candidate.stage_input_arrival_ns = input_timing.arrival_ns;
            out_candidate.stage_input_slew_ns = input_timing.slew_ns;
            out_candidate.stage_delay_ns = out_driver.gate_delay_ns;
            return true;
          };
          for (const auto early : {true, false}) {
            const auto analysis_index = early ? 0U : 1U;
            const auto& matrix = early ? input_node.clock_early_timing : input_node.clock_late_timing;
            const bool has_matrix_state = matrix.at(0U).at(input_index).valid || matrix.at(1U).at(input_index).valid;
            const auto record_worst = [&](std::size_t source_index, const FastStaTimingPoint& candidate, const FastStaDmpDriverResult& driver) -> void {
              if (output_node.domain == FastStaNodeDomain::kClock
                  && updateWorstSlewPoint(output_node.clock_worst_slew_timing, analysis_index, source_index, transition_index, candidate)
                  && net.domain == FastStaNetDomain::kClock) {
                auto& responses = net.clock_worst_slew_driver_timing;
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
              auto& matrix_target = (early ? output_node.clock_early_timing : output_node.clock_late_timing).at(target_source_index).at(transition_index);
              if (updateClockPoint(matrix_target, candidate, early)) {
                net.clock_driver_timing_by_state.at(analysis_index).at(target_source_index).at(transition_index) = driver;
              }
              auto& aggregate_target = early ? output_node.early_timing.at(transition_index) : output_node.late_timing.at(transition_index);
              if (updateClockPoint(aggregate_target, candidate, early)) {
                net.driver_timing_by_state.at(analysis_index).at(transition_index) = driver;
              }
              record_worst(target_source_index, candidate, driver);
            };
            if (has_matrix_state) {
              for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
                propagate_source(source_index, matrix.at(source_index).at(input_index));
              }
            } else {
              const auto& scalar_timing = early ? input_node.early_timing.at(input_index) : input_node.late_timing.at(input_index);
              if (scalar_timing.valid) {
                const auto source_index = scalar_timing.launch_clock_transition == FastStaTransition::kRise ? 0U : 1U;
                propagate_source(source_index, scalar_timing);
              }
            }
            if (input_node.clock_worst_slew_timing.empty() || output_node.domain != FastStaNodeDomain::kClock) {
              continue;
            }
            for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
              const auto& worst_input = input_node.clock_worst_slew_timing.at(analysis_index).at(source_index).at(input_index);
              if (sameClockWaveform(worst_input, matrix.at(source_index).at(input_index))) {
                continue;
              }
              FastStaTimingPoint candidate;
              FastStaDmpDriverResult driver;
              std::size_t target_source_index = source_index;
              if (make_driver_candidate(analysis_index, source_index, worst_input, candidate, driver, target_source_index)) {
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
    output_node.timing = {};
    output_node.early_timing = {};
    output_node.late_timing = {};
    output_node.clock_early_timing = {};
    output_node.clock_late_timing = {};
    return;
  }
  output_node.timing = selectScalarTiming(output_node.early_timing, output_node.late_timing);
}

auto propagateNetLoads(FastStaContext& context, FastStaNet& net, std::vector<FastStaNodeId>& ready_nodes, bool clock_only,
                       const FastStaDriverResponseMemo::Frame* response_memo) -> void
{
  if (net.driver_node_id >= context.nodes.size()) {
    return;
  }

  const auto& driver_node = context.nodes.at(net.driver_node_id);
  for (std::size_t load_index = 0U; load_index < net.load_node_ids.size(); ++load_index) {
    const auto load_node_id = net.load_node_ids.at(load_index);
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
      const auto receiver = context.clock_receiver_liberty_by_master.find(context.nodes.at(load_node_id).cell_master);
      if (receiver != context.clock_receiver_liberty_by_master.end())
        load_cell = &receiver->second;
    }
    auto& load_node = context.nodes.at(load_node_id);
    load_node.clock_inactive = driver_node.clock_inactive;
    load_node.clock_worst_slew_timing.clear();
    if (load_node.clock_inactive) {
      ready_nodes.push_back(load_node_id);
      continue;
    }
    load_node.early_timing = {};
    load_node.late_timing = {};
    load_node.clock_early_timing = {};
    load_node.clock_late_timing = {};
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto transition_index = transition == FastStaTransition::kRise ? 0U : 1U;
      const auto eval_load_timing = [&](std::size_t analysis_index, const FastStaTimingPoint& driver_timing, const FastStaDmpDriverResult* driver,
                                        FastStaTimingPoint& out_timing) -> bool {
        if (!driver_timing.valid) {
          return false;
        }
        auto load_timing = FastStaDmpLoadResult{.valid = true, .wire_delay_ns = 0.0, .load_slew_ns = driver_timing.slew_ns};
        if (!net.parasitic.rc_nodes.empty()) {
          const auto rc_node_id = load_index < net.load_rc_node_ids.size() ? net.load_rc_node_ids.at(load_index) : kInvalidFastStaRcNodeId;
          const auto elmore_delay_ns = FindRcTerminalElmore(net.parasitic, rc_node_id, analysis_index, transition_index);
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
        out_timing.arrival_ns += load_timing.wire_delay_ns;
        out_timing.slew_ns = std::max(0.0, load_timing.load_slew_ns);
        out_timing.stage_input_node_id = net.driver_node_id;
        out_timing.stage_input_transition = transition;
        out_timing.stage_input_arrival_ns = driver_timing.arrival_ns;
        out_timing.stage_input_slew_ns = driver_timing.slew_ns;
        out_timing.stage_delay_ns = load_timing.wire_delay_ns;
        return true;
      };
      for (const auto early : {true, false}) {
        const auto analysis_index = early ? 0U : 1U;
        const auto& matrix = early ? driver_node.clock_early_timing : driver_node.clock_late_timing;
        const bool has_matrix_state = matrix.at(0U).at(transition_index).valid || matrix.at(1U).at(transition_index).valid;
        const auto& driver_responses = net.clock_driver_timing_by_state.at(analysis_index);
        const auto propagate_load_state = [&](std::size_t source_index, const FastStaTimingPoint& driver_timing, bool use_scalar_driver) -> void {
          const auto* response = &driver_responses.at(source_index).at(transition_index);
          if (!response->valid && use_scalar_driver && net.driver_timing_by_state.size() == 2U) {
            response = &net.driver_timing_by_state.at(analysis_index).at(transition_index);
          }
          FastStaTimingPoint timing;
          if (!eval_load_timing(analysis_index, driver_timing, response, timing)) {
            return;
          }
          auto& matrix_target = (early ? load_node.clock_early_timing : load_node.clock_late_timing).at(source_index).at(transition_index);
          updateClockPoint(matrix_target, timing, early);
          auto& aggregate_target = early ? load_node.early_timing.at(transition_index) : load_node.late_timing.at(transition_index);
          updateClockPoint(aggregate_target, timing, early);
          if (load_node.domain == FastStaNodeDomain::kClock) {
            updateWorstSlewPoint(load_node.clock_worst_slew_timing, analysis_index, source_index, transition_index, timing);
          }
        };
        if (has_matrix_state) {
          for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
            propagate_load_state(source_index, matrix.at(source_index).at(transition_index), false);
          }
        } else {
          const auto& driver_timing = early ? driver_node.early_timing.at(transition_index) : driver_node.late_timing.at(transition_index);
          if (driver_timing.valid) {
            const auto source_index = driver_timing.launch_clock_transition == FastStaTransition::kRise ? 0U : 1U;
            propagate_load_state(source_index, driver_timing, true);
          }
        }
        if (load_node.domain != FastStaNodeDomain::kClock || driver_node.clock_worst_slew_timing.empty()) {
          continue;
        }
        for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
          const auto& worst_driver = driver_node.clock_worst_slew_timing.at(analysis_index).at(source_index).at(transition_index);
          const auto* response = net.clock_worst_slew_driver_timing.empty()
                                     ? nullptr
                                     : &net.clock_worst_slew_driver_timing.at(analysis_index).at(source_index).at(transition_index);
          if (sameClockWaveform(worst_driver, matrix.at(source_index).at(transition_index))
              && (driver_node.kind == FastStaNodeKind::kSource
                  || (response != nullptr && *response == driver_responses.at(source_index).at(transition_index)))) {
            continue;
          }
          FastStaTimingPoint timing;
          if (eval_load_timing(analysis_index, worst_driver, response, timing)) {
            updateWorstSlewPoint(load_node.clock_worst_slew_timing, analysis_index, source_index, transition_index, timing);
          }
        }
      }
    }
    load_node.timing = selectScalarTiming(load_node.early_timing, load_node.late_timing);
    if (load_node.timing.valid) {
      ready_nodes.push_back(load_node_id);
    }
  }
}

}  // namespace

auto ResetTiming(FastStaContext& context) -> void
{
  context.logic_tags_valid = false;
  for (auto& node : context.nodes) {
    node.timing = FastStaTimingPoint{};
    node.early_timing = {};
    node.late_timing = {};
    node.clock_early_timing = {};
    node.clock_late_timing = {};
    node.clock_worst_slew_timing = FastStaClockSlewStates<FastStaTimingPoint>{};
    node.tagged_early_timing = {};
    node.tagged_late_timing = {};
  }
  for (auto& net : context.nets) {
    net.driver_timing_by_state.clear();
    net.clock_driver_timing_by_state = {};
    net.clock_worst_slew_driver_timing = FastStaClockSlewStates<FastStaDmpDriverResult>{};
  }
}

auto ResetTiming(FastStaContext& context, const FastStaDirtyRegion& dirty_region) -> void
{
  for (const auto node_id : dirty_region.node_ids) {
    if (node_id < context.nodes.size()) {
      auto& node = context.nodes.at(node_id);
      node.timing = FastStaTimingPoint{};
      node.early_timing = {};
      node.late_timing = {};
      node.clock_early_timing = {};
      node.clock_late_timing = {};
      node.clock_worst_slew_timing = FastStaClockSlewStates<FastStaTimingPoint>{};
    }
  }
  for (const auto net_id : dirty_region.net_ids) {
    if (net_id < context.nets.size()) {
      auto& net = context.nets.at(net_id);
      net.driver_timing_by_state.clear();
      net.clock_driver_timing_by_state = {};
      net.clock_worst_slew_driver_timing = FastStaClockSlewStates<FastStaDmpDriverResult>{};
    }
  }
}

auto HasCompleteSinkTiming(const FastStaContext& context) -> bool
{
  const auto check_sink = [](const FastStaNode& node) -> bool {
    return node.domain != FastStaNodeDomain::kClock || node.kind != FastStaNodeKind::kSink || node.timing.valid || node.clock_inactive;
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
           || (valid(node.timing) && has_sparse_local(node.clock_early_timing, node.early_timing)
               && has_sparse_local(node.clock_late_timing, node.late_timing));
  };
  return std::ranges::all_of(context.nodes, check_clock_node);
}

auto HasTimingPropagationState(const FastStaContext& context) -> bool
{
  if (!context.timing_arcs.empty() || !context.timing_launches.empty() || !context.timing_checks.empty()) {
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
  if (node.domain != FastStaNodeDomain::kClock || node.clock_inactive || FastStaConstraints::isPropagated(context, node.clock_name)) {
    return;
  }
  const auto apply_point = [&](bool early, FastStaTimingPoint& point) -> void {
    if (!point.valid) {
      return;
    }
    point.arrival_ns = 0.0;
    point.slew_ns = context.root_input_slew_ns;
    for (const auto& constraint : context.constraints.clock_transitions) {
      if ((early ? constraint.min : constraint.max) && FastStaConstraints::transitionMatches(constraint.transition, point.launch_clock_transition)
          && std::ranges::any_of(constraint.clocks,
                                 [&](const auto& object) -> bool { return FastStaConstraints::matches(context, object, node_id, point.clock_name); })) {
        point.slew_ns = constraint.value_ns;
      }
    }
  };
  for (const auto early : {true, false}) {
    auto& states = early ? node.early_timing : node.late_timing;
    for (auto& point : states) {
      apply_point(early, point);
    }
    auto& matrix = early ? node.clock_early_timing : node.clock_late_timing;
    for (auto& row : matrix) {
      for (auto& point : row) {
        apply_point(early, point);
      }
    }
    if (!node.clock_worst_slew_timing.empty()) {
      for (auto& row : node.clock_worst_slew_timing.at(early ? 0U : 1U)) {
        for (auto& point : row) {
          apply_point(early, point);
        }
      }
    }
  }
  node.timing = selectScalarTiming(node.early_timing, node.late_timing);
}

}  // namespace

auto PropagateReadyQueue(FastStaContext& context, std::queue<FastStaNodeId>& ready_nodes, bool clock_only) -> void
{
  std::optional<FastStaDriverResponseMemo::Frame> response_memo;
  if (context.driver_response_memo != nullptr)
    response_memo = context.driver_response_memo->prepare(context.liberty_cell_by_master, &context.clock_receiver_liberty_by_master);
  const auto* response_memo_ptr = response_memo.has_value() ? &*response_memo : nullptr;
  if (clock_only) {
    std::vector<FastStaNodeId> pending;
    while (!ready_nodes.empty()) {
      pending.push_back(ready_nodes.front());
      ready_nodes.pop();
    }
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
        const auto output_node_id = findBufferOutputNode(context, node_id, node);
        if (output_node_id < context.nodes.size()) {
          auto& output_node = context.nodes.at(output_node_id);
          if (!output_node.output_net_ids.empty() && output_node.output_net_ids.front() < context.nets.size()) {
            propagateBufferOutput(context, output_node_id, context.nets.at(output_node.output_net_ids.front()), response_memo_ptr);
          } else {
            output_node.timing = node.timing;
            output_node.early_timing = node.early_timing;
            output_node.late_timing = node.late_timing;
            output_node.clock_early_timing = node.clock_early_timing;
            output_node.clock_late_timing = node.clock_late_timing;
            output_node.clock_worst_slew_timing = node.clock_worst_slew_timing;
          }
          if (output_node.timing.valid || output_node.clock_inactive) {
            pending.push_back(output_node_id);
          }
        }
        continue;
      }
      for (const auto net_id : node.output_net_ids) {
        if (net_id < context.nets.size() && context.nets.at(net_id).domain == FastStaNetDomain::kClock) {
          propagateNetLoads(context, context.nets.at(net_id), pending, true, response_memo_ptr);
        }
      }
    }
    return;
  }
  std::vector<FastStaNodeId> current_nodes;
  while (!ready_nodes.empty()) {
    current_nodes.push_back(ready_nodes.front());
    ready_nodes.pop();
  }
  // prepare() has proved the active clock graph acyclic; no empirical cutoff.
  while (!current_nodes.empty()) {
    std::vector<std::vector<FastStaNodeId>> next_nodes(current_nodes.size());
    std::vector<FastStaNodeId> deferred_multi_outputs(current_nodes.size(), kInvalidFastStaNodeId);
    std::exception_ptr worker_exception;
#pragma omp parallel for schedule(static) num_threads(static_cast<int>(context.worker_count)) if (current_nodes.size() > 1U && context.worker_count > 1U)
    for (auto index = std::ptrdiff_t{0}; index < std::ssize(current_nodes); ++index) {
      try {
        const auto node_id = current_nodes.at(static_cast<std::size_t>(index));
        auto& node_ready = next_nodes.at(static_cast<std::size_t>(index));
        if (node_id >= context.nodes.size()) {
          continue;
        }
        auto& node = context.nodes.at(node_id);
        if (clock_only && node.domain != FastStaNodeDomain::kClock) {
          continue;
        }
        applyClockView(context, node_id, node);
        if (node.kind == FastStaNodeKind::kBufferInput) {
          const auto output_node_id = findBufferOutputNode(context, node_id, node);
          if (output_node_id < context.nodes.size()) {
            const auto multi = context.clock_cell_inputs_by_output.find(output_node_id);
            if (multi != context.clock_cell_inputs_by_output.end() && multi->second.size() > 1U) {
              deferred_multi_outputs.at(static_cast<std::size_t>(index)) = output_node_id;
            } else {
              auto& output_node = context.nodes.at(output_node_id);
              if (!output_node.output_net_ids.empty() && output_node.output_net_ids.front() < context.nets.size()) {
                propagateBufferOutput(context, output_node_id, context.nets.at(output_node.output_net_ids.front()), response_memo_ptr);
              } else {
                output_node.timing = node.timing;
                output_node.early_timing = node.early_timing;
                output_node.late_timing = node.late_timing;
                output_node.clock_early_timing = node.clock_early_timing;
                output_node.clock_late_timing = node.clock_late_timing;
                output_node.clock_worst_slew_timing = node.clock_worst_slew_timing;
              }
              if (output_node.timing.valid || output_node.clock_inactive) {
                node_ready.push_back(output_node_id);
              }
            }
          }
          continue;
        }
        for (auto net_id : node.output_net_ids) {
          if (net_id < context.nets.size() && (!clock_only || context.nets.at(net_id).domain == FastStaNetDomain::kClock)) {
            propagateNetLoads(context, context.nets.at(net_id), node_ready, clock_only, response_memo_ptr);
          }
        }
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
    std::ranges::sort(deferred_multi_outputs);
    deferred_multi_outputs.erase(std::ranges::unique(deferred_multi_outputs).begin(), deferred_multi_outputs.end());
    for (const auto output_node_id : deferred_multi_outputs) {
      if (output_node_id >= context.nodes.size()) {
        continue;
      }
      auto& output_node = context.nodes.at(output_node_id);
      if (!output_node.output_net_ids.empty() && output_node.output_net_ids.front() < context.nets.size()) {
        propagateBufferOutput(context, output_node_id, context.nets.at(output_node.output_net_ids.front()), response_memo_ptr);
      }
      if (output_node.timing.valid || output_node.clock_inactive) {
        current_nodes.push_back(output_node_id);
      }
    }
  }
}

auto SeedClockSources(FastStaContext& context) -> void
{
  for (const auto source_id : context.clock_source_node_ids) {
    auto& source = context.nodes.at(source_id);
    source.clock_early_timing = {};
    source.clock_late_timing = {};
    source.clock_worst_slew_timing.clear();
    source.timing = FastStaTimingPoint{.arrival_ns = 0.0, .slew_ns = std::max(0.0, context.root_input_slew_ns), .valid = true};
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto index = TransitionIndex(transition);
      for (const auto early : {true, false}) {
        auto seeded = source.timing;
        seeded.clock_name = source.clock_name;
        seeded.launch_node_id = source_id;
        seeded.launch_clock_node_id = source_id;
        seeded.launch_clock_transition = transition;
        seeded.arrival_ns = 0.0;
        for (const auto& slew : context.constraints.clock_transitions) {
          if ((early ? slew.min : slew.max) && FastStaConstraints::transitionMatches(slew.transition, transition)
              && std::ranges::any_of(slew.clocks,
                                     [&](const auto& clock) -> bool { return FastStaConstraints::matches(context, clock, source_id, source.clock_name); })) {
            seeded.slew_ns = slew.value_ns;
          }
        }
        FastStaEvents::startPath(context, seeded, transition);
        auto& aggregate = early ? source.early_timing.at(index) : source.late_timing.at(index);
        aggregate = seeded;
        auto& matrix_slot = early ? source.clock_early_timing.at(index).at(index) : source.clock_late_timing.at(index).at(index);
        matrix_slot = seeded;
        updateWorstSlewPoint(source.clock_worst_slew_timing, early ? 0U : 1U, index, index, seeded);
      }
    }
    source.timing = selectScalarTiming(source.early_timing, source.late_timing);
  }
}

}  // namespace fast_sta

namespace {

// Neighbors of a clock net are unknown before signal routing and independent
// from net to net, so one branch can see its lateral capacitance coupled (late)
// while another sees it grounded (early). The spread of a sink pair is therefore
// the late delay of one branch minus the early delay of the other, both measured
// below the pin where the two paths diverge: the shared path above that pin is
// one physical delay and cancels.
auto CrossCornerSkewNs(const FastStaContext& context) -> double
{
  constexpr double unset = std::numeric_limits<double>::infinity();
  const auto count = context.nodes.size();
  std::vector<double> latest(count, -unset);
  std::vector<double> earliest(count, unset);
  std::vector<char> owned;
  if (context.owner_clock_scope_available) {
    owned.assign(count, 0);
    for (const auto node_id : context.owned_clock_sink_node_ids)
      if (node_id < count)
        owned[node_id] = 1;
  }
  const auto children_of = [&](FastStaNodeId node_id, std::vector<FastStaNodeId>& children) -> void {
    children.clear();
    const auto& node = context.nodes[node_id];
    if (node.kind == FastStaNodeKind::kSink)
      return;
    if (node.kind == FastStaNodeKind::kBufferInput) {
      if (const auto direct = context.clock_cell_output_by_input.find(node_id);
          direct != context.clock_cell_output_by_input.end() && direct->second < count && direct->second != node_id) {
        children.push_back(direct->second);
        return;
      }
      const auto output = context.buffer_output_node_id_by_inst.find(node.inst_name);
      if (output != context.buffer_output_node_id_by_inst.end() && output->second < count && output->second != node_id)
        children.push_back(output->second);
      return;
    }
    for (const auto net_id : node.output_net_ids) {
      if (net_id >= context.nets.size() || context.nets[net_id].domain != FastStaNetDomain::kClock)
        continue;
      for (const auto load_id : context.nets[net_id].load_node_ids)
        if (load_id < count && context.nodes[load_id].domain == FastStaNodeDomain::kClock)
          children.push_back(load_id);
    }
  };
  double cross_ns = 0.0;
  std::vector<char> visited(count, 0);
  std::vector<std::pair<FastStaNodeId, bool>> stack;
  std::vector<FastStaNodeId> children;
  for (const auto source_id : context.clock_source_node_ids)
    if (source_id < count)
      stack.emplace_back(source_id, false);
  while (!stack.empty()) {
    const auto [node_id, leaving] = stack.back();
    if (!leaving) {
      if (visited[node_id] != 0) {
        stack.pop_back();
        continue;
      }
      visited[node_id] = 1;
      stack.back().second = true;
      children_of(node_id, children);
      for (const auto child : children)
        if (visited[child] == 0)
          stack.emplace_back(child, false);
      continue;
    }
    stack.pop_back();
    const auto& node = context.nodes[node_id];
    const auto& late = node.late_timing.at(0U);
    const auto& early = node.early_timing.at(0U);
    if (node.kind == FastStaNodeKind::kSink) {
      if (node.domain == FastStaNodeDomain::kClock && (owned.empty() || owned[node_id] != 0) && late.valid && early.valid) {
        latest[node_id] = late.arrival_ns;
        earliest[node_id] = early.arrival_ns;
      }
      continue;
    }
    children_of(node_id, children);
    // The worst pair below this pin uses the latest and the earliest child,
    // or the runner-up of one of them when both are the same child.
    std::array<FastStaNodeId, 2U> late_rank{kInvalidFastStaNodeId, kInvalidFastStaNodeId};
    std::array<FastStaNodeId, 2U> early_rank{kInvalidFastStaNodeId, kInvalidFastStaNodeId};
    for (const auto child : children) {
      if (latest[child] == -unset)
        continue;
      latest[node_id] = std::max(latest[node_id], latest[child]);
      earliest[node_id] = std::min(earliest[node_id], earliest[child]);
      if (late_rank[0] == kInvalidFastStaNodeId || latest[child] > latest[late_rank[0]]) {
        late_rank[1] = late_rank[0];
        late_rank[0] = child;
      } else if (late_rank[1] == kInvalidFastStaNodeId || latest[child] > latest[late_rank[1]]) {
        late_rank[1] = child;
      }
      if (early_rank[0] == kInvalidFastStaNodeId || earliest[child] < earliest[early_rank[0]]) {
        early_rank[1] = early_rank[0];
        early_rank[0] = child;
      } else if (early_rank[1] == kInvalidFastStaNodeId || earliest[child] < earliest[early_rank[1]]) {
        early_rank[1] = child;
      }
    }
    const double shared_ns = late.valid && early.valid ? late.arrival_ns - early.arrival_ns : 0.0;
    for (const auto late_child : late_rank)
      for (const auto early_child : early_rank)
        if (late_child != kInvalidFastStaNodeId && early_child != kInvalidFastStaNodeId && late_child != early_child)
          cross_ns = std::max(cross_ns, latest[late_child] - earliest[early_child] - shared_ns);
  }
  return cross_ns;
}

}  // namespace

auto FastStaTiming::calcSkew(const FastStaContext& context) -> FastStaSkewSummary
{
  // A declaration-scoped complete view retains whole-design timing, but does
  // not own a physical clock span. In particular, do not mix other clocks'
  // sinks into an apparent skew certificate or an other-clock veto.
  if (context.propagate_all_clocks && !context.owner_clock_scope_available)
    return {};
  FastStaSkewSummary summary;
  summary.min_arrival_ns = std::numeric_limits<double>::infinity();
  summary.max_arrival_ns = -std::numeric_limits<double>::infinity();
  const auto consider = [&](FastStaNodeId node_id) -> void {
    if (node_id >= context.nodes.size()) {
      return;
    }
    const auto& node = context.nodes.at(node_id);
    if (node.domain != FastStaNodeDomain::kClock || node.kind != FastStaNodeKind::kSink || !node.timing.valid) {
      return;
    }
    if (node.timing.arrival_ns < summary.min_arrival_ns) {
      summary.min_arrival_ns = node.timing.arrival_ns;
      summary.min_sink_node_id = node_id;
      summary.min_sink_name = node.name;
    }
    if (node.timing.arrival_ns > summary.max_arrival_ns) {
      summary.max_arrival_ns = node.timing.arrival_ns;
      summary.max_sink_node_id = node_id;
      summary.max_sink_name = node.name;
    }
  };
  if (context.owner_clock_scope_available) {
    for (const auto node_id : context.owned_clock_sink_node_ids) {
      consider(node_id);
    }
  } else {
    for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
      consider(node_id);
    }
  }
  summary.valid = summary.min_sink_node_id != kInvalidFastStaNodeId && summary.max_sink_node_id != kInvalidFastStaNodeId;
  if (summary.valid) {
    summary.skew_ns = std::max(0.0, summary.max_arrival_ns - summary.min_arrival_ns);
    // The reported arrivals are the late (coupled) corner. Balance must also hold
    // when two branches sit at opposite corners below their divergence point.
    summary.skew_ns = std::max(summary.skew_ns, CrossCornerSkewNs(context));
  } else {
    summary.min_arrival_ns = 0.0;
    summary.max_arrival_ns = 0.0;
  }
  return summary;
}

}  // namespace icts
