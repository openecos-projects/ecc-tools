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
 * @file WrapperClockReader.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Clock readback helpers for the iCTS iDB wrapper
 */
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbTerm.h"
#include "LibParserCpp.hh"
#include "Logger.hh"
#include "Wrapper.hh"
#include "adapter/sdc/clock_trace/ClockTrace.hh"
#include "builder.h"
#include "def_service.h"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "liberty/Lib.hh"

namespace icts {
namespace {

auto convertIdbPinType(idb::IdbConnectType idb_pin_type, idb::IdbConnectDirection idb_pin_direction) -> PinType
{
  if (idb_pin_type == idb::IdbConnectType::kClock) {
    return PinType::kClock;
  }
  if (idb_pin_direction == idb::IdbConnectDirection::kOutput) {
    return PinType::kOut;
  }
  if (idb_pin_direction == idb::IdbConnectDirection::kInput) {
    return PinType::kIn;
  }
  if (idb_pin_direction == idb::IdbConnectDirection::kInOut) {
    return PinType::kInOut;
  }
  return PinType::kOther;
}

struct IdbClockNetPins
{
  idb::IdbPin* driver = nullptr;
  std::vector<idb::IdbPin*> loads;
  // Non-driver top-level IO pins: connected to the net, never clock sinks.
  std::vector<idb::IdbPin*> ignore_loads;
};

struct CtsInstClassification
{
  InstType type = InstType::kUnknown;
  std::string role = "unknown_boundary";
  std::string reason = "unclassified";
  std::string input_pin_name;
  std::string output_pin_name;
};

auto appendUniqueIdbPin(std::vector<idb::IdbPin*>& pins, std::unordered_set<idb::IdbPin*>& seen_pins, idb::IdbPin* idb_pin) -> void
{
  if (idb_pin == nullptr || !seen_pins.insert(idb_pin).second) {
    return;
  }
  pins.push_back(idb_pin);
}

auto isLibertyClockGateOutput(const Wrapper& wrapper, idb::IdbPin* idb_pin) -> bool
{
  auto* inst = idb_pin == nullptr ? nullptr : idb_pin->get_instance();
  auto* master = inst == nullptr ? nullptr : inst->get_cell_master();
  auto* term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
  if (master == nullptr || term == nullptr) {
    return false;
  }
  auto* lib_cell = wrapper.findLibertyCell(master->get_name());
  auto* lib_port = lib_cell == nullptr ? nullptr : lib_cell->get_cell_port_or_port_bus(term->get_name().c_str());
  return lib_cell != nullptr && lib_cell->isICG() && lib_port != nullptr && lib_port->isOutput() != 0U;
}

auto collectIdbClockNetPins(const Wrapper& wrapper, idb::IdbNet* idb_net) -> IdbClockNetPins
{
  IdbClockNetPins net_pins;
  if (idb_net == nullptr) {
    return net_pins;
  }

  std::vector<idb::IdbPin*> all_pins;
  const auto io_pin_count = idb_net->get_io_pins() == nullptr ? 0U : idb_net->get_io_pins()->get_pin_list().size();
  const auto inst_pin_count = idb_net->get_instance_pin_list() == nullptr ? 0U : idb_net->get_instance_pin_list()->get_pin_list().size();
  all_pins.reserve(io_pin_count + inst_pin_count);
  std::unordered_set<idb::IdbPin*> seen_pins;
  seen_pins.reserve(io_pin_count + inst_pin_count);
  if (idb_net->get_io_pins() != nullptr) {
    for (auto* idb_pin : idb_net->get_io_pins()->get_pin_list()) {
      appendUniqueIdbPin(all_pins, seen_pins, idb_pin);
    }
  }
  if (idb_net->get_instance_pin_list() != nullptr) {
    for (auto* idb_pin : idb_net->get_instance_pin_list()->get_pin_list()) {
      appendUniqueIdbPin(all_pins, seen_pins, idb_pin);
    }
  }

  std::vector<idb::IdbPin*> driver_candidates;
  for (auto* idb_pin : all_pins) {
    auto* idb_term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
    if (idb_term == nullptr) {
      continue;
    }
    if (!idb_pin->is_io_pin()
        && (idb_term->get_direction() == idb::IdbConnectDirection::kOutput || idb_term->get_direction() == idb::IdbConnectDirection::kOutputTriState
            || isLibertyClockGateOutput(wrapper, idb_pin))) {
      driver_candidates.push_back(idb_pin);
    }
  }

  if (driver_candidates.empty()) {
    for (auto* idb_pin : all_pins) {
      auto* idb_term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
      if (idb_term != nullptr && idb_pin->is_io_pin() && idb_term->get_direction() == idb::IdbConnectDirection::kInput) {
        driver_candidates.push_back(idb_pin);
      }
    }
  }

  if (driver_candidates.empty()) {
    for (auto* idb_pin : all_pins) {
      auto* idb_term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
      if (idb_term != nullptr && idb_pin->is_io_pin() && idb_term->get_direction() == idb::IdbConnectDirection::kInOut) {
        driver_candidates.push_back(idb_pin);
      }
    }
  }

  net_pins.driver = driver_candidates.size() == 1U ? driver_candidates.front() : nullptr;

  for (auto* idb_pin : all_pins) {
    if (idb_pin == net_pins.driver) {
      continue;
    }
    // A top-level IO pin that does not drive the net is an ignore load. It has
    // no Liberty capacitance and CTS never balances or moves a port, so it
    // stays connected to its net and never becomes a clock sink.
    if (idb_pin->is_io_pin()) {
      net_pins.ignore_loads.push_back(idb_pin);
    } else {
      net_pins.loads.push_back(idb_pin);
    }
  }
  return net_pins;
}

auto termName(idb::IdbPin* idb_pin) -> std::string
{
  auto* term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
  return term == nullptr ? std::string{} : term->get_name();
}

auto isInputLike(idb::IdbPin* idb_pin) -> bool
{
  auto* term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
  if (term == nullptr) {
    return false;
  }
  return term->get_direction() == idb::IdbConnectDirection::kInput || term->get_direction() == idb::IdbConnectDirection::kInOut;
}

auto isOutputLike(idb::IdbPin* idb_pin) -> bool
{
  auto* term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
  if (term == nullptr) {
    return false;
  }
  return term->get_direction() == idb::IdbConnectDirection::kOutput || term->get_direction() == idb::IdbConnectDirection::kOutputTriState
         || term->get_direction() == idb::IdbConnectDirection::kInOut;
}

auto findLibCell(const Wrapper& wrapper, idb::IdbInstance* idb_inst) -> idb::LibCell*
{
  auto* cell_master = idb_inst == nullptr ? nullptr : idb_inst->get_cell_master();
  if (cell_master == nullptr) {
    return nullptr;
  }
  return wrapper.findLibertyCell(cell_master->get_name());
}

auto findLibPort(idb::LibCell* lib_cell, idb::IdbPin* idb_pin) -> idb::LibPort*
{
  if (lib_cell == nullptr || idb_pin == nullptr) {
    return nullptr;
  }
  const auto port_name = termName(idb_pin);
  if (port_name.empty()) {
    return nullptr;
  }
  return lib_cell->get_cell_port_or_port_bus(port_name.c_str());
}

auto resolveInstPinByLibPort(idb::IdbInstance* idb_inst, idb::LibPort* lib_port) -> idb::IdbPin*
{
  if (idb_inst == nullptr || lib_port == nullptr || idb_inst->get_pin_list() == nullptr) {
    return nullptr;
  }
  const std::string port_name = lib_port->get_port_name();
  for (auto* idb_pin : idb_inst->get_pin_list()->get_pin_list()) {
    if (idb_pin == nullptr) {
      continue;
    }
    if (termName(idb_pin) == port_name || idb_pin->get_pin_name() == port_name) {
      return idb_pin;
    }
  }
  return nullptr;
}

auto libertyExpressionUsesPort(LibertyExpr* expression, const std::string& port_name) -> bool
{
  if (expression == nullptr || port_name.empty()) {
    return false;
  }

  std::vector<LibertyExpr*> stack = {expression};
  std::vector<LibertyExpr*> owned_exprs;
  while (!stack.empty()) {
    auto* current = stack.back();
    stack.pop_back();
    if (current == nullptr) {
      continue;
    }
    if (current->port_name != nullptr && port_name == current->port_name) {
      for (auto* owned_expr : owned_exprs) {
        liberty_free_expr(owned_expr);
      }
      return true;
    }

    auto* left_expr = liberty_get_expr_left(current);
    if (left_expr != nullptr) {
      stack.push_back(left_expr);
      owned_exprs.push_back(left_expr);
    }
    auto* right_expr = liberty_get_expr_right(current);
    if (right_expr != nullptr) {
      stack.push_back(right_expr);
      owned_exprs.push_back(right_expr);
    }
  }
  for (auto* owned_expr : owned_exprs) {
    liberty_free_expr(owned_expr);
  }
  return false;
}

auto outputFunctionUsesInput(idb::LibCell* lib_cell, idb::IdbPin* output_pin, idb::IdbPin* input_pin) -> bool
{
  if (lib_cell == nullptr || output_pin == nullptr || input_pin == nullptr) {
    return false;
  }
  auto* output_port = findLibPort(lib_cell, output_pin);
  if (output_port == nullptr || output_port->get_func_expr() == nullptr) {
    return false;
  }
  return libertyExpressionUsesPort(output_port->get_func_expr(), termName(input_pin));
}

auto collectInputPins(idb::IdbInstance* idb_inst) -> std::vector<idb::IdbPin*>
{
  std::vector<idb::IdbPin*> input_pins;
  if (idb_inst == nullptr || idb_inst->get_pin_list() == nullptr) {
    return input_pins;
  }
  for (auto* idb_pin : idb_inst->get_pin_list()->get_pin_list()) {
    if (isInputLike(idb_pin)) {
      input_pins.push_back(idb_pin);
    }
  }
  return input_pins;
}

auto collectOutputPins(idb::IdbInstance* idb_inst) -> std::vector<idb::IdbPin*>
{
  std::vector<idb::IdbPin*> output_pins;
  if (idb_inst == nullptr || idb_inst->get_pin_list() == nullptr) {
    return output_pins;
  }
  for (auto* idb_pin : idb_inst->get_pin_list()->get_pin_list()) {
    if (isOutputLike(idb_pin)) {
      output_pins.push_back(idb_pin);
    }
  }
  return output_pins;
}

auto collectClockInputPins(idb::IdbInstance* idb_inst) -> std::vector<idb::IdbPin*>
{
  std::vector<idb::IdbPin*> clock_input_pins;
  for (auto* idb_pin : collectInputPins(idb_inst)) {
    auto* idb_net = idb_pin == nullptr ? nullptr : idb_pin->get_net();
    if (idb_net != nullptr && idb_net->is_clock()) {
      clock_input_pins.push_back(idb_pin);
    }
  }
  return clock_input_pins;
}

auto isLibertyClockPin(idb::LibCell* lib_cell, idb::IdbPin* idb_pin) -> bool
{
  auto* lib_port = findLibPort(lib_cell, idb_pin);
  return lib_port != nullptr && (lib_port->isClock() || lib_port->get_is_clock_pin());
}

auto isClockGateClockPin(idb::LibCell* lib_cell, idb::IdbPin* idb_pin) -> bool
{
  auto* lib_port = findLibPort(lib_cell, idb_pin);
  return lib_port != nullptr && (lib_port->get_clock_gate_clock_pin() || lib_port->isClock());
}

auto isSequentialCheckClockPin(idb::LibCell* lib_cell, idb::IdbPin* idb_pin) -> bool
{
  if (lib_cell == nullptr || idb_pin == nullptr) {
    return false;
  }
  const auto pin_name = termName(idb_pin);
  if (pin_name.empty()) {
    return false;
  }
  for (auto& arc_set : lib_cell->get_cell_arcs()) {
    if (arc_set == nullptr) {
      continue;
    }
    for (auto& arc : arc_set->get_arcs()) {
      auto* lib_arc = arc.get();
      if (lib_arc != nullptr && lib_arc->isCheckArc() != 0U && pin_name == lib_arc->get_src_port()) {
        return true;
      }
    }
  }
  return false;
}

auto isSequentialClockToOutputArc(idb::LibCell* lib_cell, idb::IdbPin* idb_pin) -> bool
{
  if (lib_cell == nullptr || idb_pin == nullptr) {
    return false;
  }
  const auto pin_name = termName(idb_pin);
  if (pin_name.empty()) {
    return false;
  }
  for (auto& arc_set : lib_cell->get_cell_arcs()) {
    if (arc_set == nullptr) {
      continue;
    }
    for (auto& arc : arc_set->get_arcs()) {
      auto* lib_arc = arc.get();
      if (lib_arc == nullptr || pin_name != lib_arc->get_src_port()) {
        continue;
      }
      const auto timing_type = lib_arc->get_timing_type();
      if (timing_type != idb::LibArc::TimingType::kRisingEdge && timing_type != idb::LibArc::TimingType::kFallingEdge) {
        continue;
      }
      auto* output_port = lib_cell->get_cell_port_or_port_bus(lib_arc->get_snk_port());
      if (output_port != nullptr && output_port->isOutput() != 0U) {
        return true;
      }
    }
  }
  return false;
}

auto isCombinationalTimingType(idb::LibArc::TimingType timing_type) -> bool
{
  return timing_type == idb::LibArc::TimingType::kComb || timing_type == idb::LibArc::TimingType::kCombRise || timing_type == idb::LibArc::TimingType::kCombFall
         || timing_type == idb::LibArc::TimingType::kDefault;
}

auto hasTransparentDataArcForClockPin(idb::LibCell* lib_cell, idb::IdbPin* clock_pin) -> bool
{
  if (lib_cell == nullptr || clock_pin == nullptr) {
    return false;
  }
  const auto clock_pin_name = termName(clock_pin);
  if (clock_pin_name.empty()) {
    return false;
  }
  for (auto& arc_set : lib_cell->get_cell_arcs()) {
    if (arc_set == nullptr) {
      continue;
    }
    for (auto& arc : arc_set->get_arcs()) {
      auto* lib_arc = arc.get();
      if (lib_arc == nullptr || !isCombinationalTimingType(lib_arc->get_timing_type())) {
        continue;
      }
      if (clock_pin_name == lib_arc->get_src_port()) {
        continue;
      }
      auto* src_port = lib_cell->get_cell_port_or_port_bus(lib_arc->get_src_port());
      auto* snk_port = lib_cell->get_cell_port_or_port_bus(lib_arc->get_snk_port());
      if (src_port != nullptr && src_port->isInput() != 0U && snk_port != nullptr && snk_port->isOutput() != 0U) {
        return true;
      }
    }
  }
  return false;
}

auto hasSequentialClockPinEvidence(idb::LibCell* lib_cell, idb::IdbPin* idb_pin) -> bool
{
  return isLibertyClockPin(lib_cell, idb_pin) || isSequentialCheckClockPin(lib_cell, idb_pin) || isSequentialClockToOutputArc(lib_cell, idb_pin)
         || (idb_pin != nullptr && idb_pin->is_flip_flop_clk());
}

auto classifySequentialInst(idb::LibCell* lib_cell, idb::IdbPin* primary_clock_pin) -> CtsInstClassification
{
  if (primary_clock_pin != nullptr && hasTransparentDataArcForClockPin(lib_cell, primary_clock_pin)) {
    return {.type = InstType::kLatch, .role = "latch_sink", .reason = "liberty_latch_transparent_data_arc", .input_pin_name = {}, .output_pin_name = {}};
  }
  if (primary_clock_pin != nullptr && hasSequentialClockPinEvidence(lib_cell, primary_clock_pin)) {
    return {.type = InstType::kFlipFlop, .role = "sequential_sink", .reason = "liberty_sequential_clock_pin", .input_pin_name = {}, .output_pin_name = {}};
  }
  return {.type = InstType::kFlipFlop, .role = "sequential_sink", .reason = "liberty_sequential_cell", .input_pin_name = {}, .output_pin_name = {}};
}

auto countDirectClockSinks(const Wrapper& wrapper, idb::IdbNet* idb_net) -> std::size_t
{
  std::size_t sink_count = 0U;
  if (idb_net == nullptr || idb_net->get_instance_pin_list() == nullptr) {
    return sink_count;
  }
  for (auto* idb_pin : idb_net->get_instance_pin_list()->get_pin_list()) {
    if (idb_pin == nullptr || idb_pin->is_io_pin() || !isInputLike(idb_pin)) {
      continue;
    }
    auto* inst = idb_pin->get_instance();
    auto* lib_cell = findLibCell(wrapper, inst);
    auto* cell_master = inst == nullptr ? nullptr : inst->get_cell_master();
    if ((lib_cell != nullptr && lib_cell->isSequentialCell() && !lib_cell->isICG() && hasSequentialClockPinEvidence(lib_cell, idb_pin))
        || (cell_master != nullptr && cell_master->is_block() && isLibertyClockPin(lib_cell, idb_pin)) || idb_pin->is_flip_flop_clk()) {
      ++sink_count;
    }
  }
  return sink_count;
}

auto hasClockSinkOutput(const Wrapper& wrapper, idb::LibCell* lib_cell, idb::IdbInstance* idb_inst, idb::IdbPin* clock_input_pin) -> bool
{
  for (auto* output_pin : collectOutputPins(idb_inst)) {
    if (!outputFunctionUsesInput(lib_cell, output_pin, clock_input_pin)) {
      continue;
    }
    auto* output_net = output_pin == nullptr ? nullptr : output_pin->get_net();
    if (countDirectClockSinks(wrapper, output_net) > 0U) {
      return true;
    }
  }
  return false;
}

auto makeBoundaryClassification(const std::string& role, const std::string& reason) -> CtsInstClassification
{
  return CtsInstClassification{
      .type = role == "clock_logic_boundary" ? InstType::kClockLogic : InstType::kBoundaryLoad,
      .role = role,
      .reason = reason,
      .input_pin_name = {},
      .output_pin_name = {},
  };
}

auto classifyCtsInstFromIdbInst(const Wrapper& wrapper, idb::IdbInstance* idb_inst) -> CtsInstClassification
{
  if (idb_inst == nullptr) {
    return {.type = InstType::kUnknown, .role = "unknown_boundary", .reason = "null_idb_inst", .input_pin_name = {}, .output_pin_name = {}};
  }
  auto* cell_master = idb_inst->get_cell_master();
  if (cell_master != nullptr && cell_master->is_block()) {
    return {.type = InstType::kMacroBlock, .role = "macro_clock_sink", .reason = "idb_macro_block", .input_pin_name = {}, .output_pin_name = {}};
  }

  if (cell_master != nullptr && cell_master->is_pad()) {
    return {.type = InstType::kIoPad, .role = "io_pad", .reason = "idb_io_pad", .input_pin_name = {}, .output_pin_name = {}};
  }

  auto* lib_cell = findLibCell(wrapper, idb_inst);
  const auto clock_input_pins = collectClockInputPins(idb_inst);
  auto* primary_clock_pin = clock_input_pins.empty() ? nullptr : clock_input_pins.front();

  if (lib_cell != nullptr && lib_cell->isICG()) {
    return {.type = InstType::kClockGate,
            .role = "integrated_clock_gate",
            .reason = primary_clock_pin == nullptr || isClockGateClockPin(lib_cell, primary_clock_pin) ? "liberty_clock_gate" : "liberty_clock_gate_cell",
            .input_pin_name = {},
            .output_pin_name = {}};
  }

  if (lib_cell != nullptr && lib_cell->isSequentialCell()) {
    return classifySequentialInst(lib_cell, primary_clock_pin);
  }

  if (lib_cell != nullptr && (lib_cell->isBuffer() || lib_cell->isInverter())) {
    idb::LibPort* input_port = nullptr;
    idb::LibPort* output_port = nullptr;
    lib_cell->bufferPorts(input_port, output_port);
    auto* input_pin = resolveInstPinByLibPort(idb_inst, input_port);
    auto* output_pin = resolveInstPinByLibPort(idb_inst, output_port);
    if (input_pin != nullptr && output_pin != nullptr) {
      return {.type = lib_cell->isBuffer() ? InstType::kBuffer : InstType::kInverter,
              .role = lib_cell->isBuffer() ? "clock_buffer" : "clock_inverter",
              .reason = lib_cell->isBuffer() ? "liberty_buffer" : "liberty_inverter",
              .input_pin_name = termName(input_pin),
              .output_pin_name = termName(output_pin)};
    }
  }

  if (clock_input_pins.size() > 1U) {
    return {.type = InstType::kMux, .role = "clock_mux", .reason = "multi_clock_input_boundary", .input_pin_name = {}, .output_pin_name = {}};
  }

  if (primary_clock_pin != nullptr && hasClockSinkOutput(wrapper, lib_cell, idb_inst, primary_clock_pin)) {
    return makeBoundaryClassification("clock_logic_boundary", "clock_dependent_output_feeds_clock_sinks");
  }

  if (idb_inst->is_flip_flop()) {
    return {.type = InstType::kFlipFlop, .role = "sequential_sink", .reason = "idb_flip_flop", .input_pin_name = {}, .output_pin_name = {}};
  }

  if (idb_inst->is_clock_instance()) {
    return makeBoundaryClassification("clock_load_boundary", "clock_net_boundary_load");
  }
  return {.type = InstType::kUnknown, .role = "non_clock_unknown", .reason = "non_clock_unknown", .input_pin_name = {}, .output_pin_name = {}};
}

auto ctsPinFullName(idb::IdbPin* idb_pin, Inst* cts_inst) -> std::string
{
  const auto pin_name = termName(idb_pin);
  if (pin_name.empty()) {
    return {};
  }
  return cts_inst == nullptr ? pin_name : cts_inst->get_name() + "/" + pin_name;
}

auto directionName(idb::IdbConnectDirection direction) -> const char*
{
  switch (direction) {
    case idb::IdbConnectDirection::kNone:
      return "none";
    case idb::IdbConnectDirection::kInput:
      return "input";
    case idb::IdbConnectDirection::kOutput:
      return "output";
    case idb::IdbConnectDirection::kOutputTriState:
      return "output_tristate";
    case idb::IdbConnectDirection::kInOut:
      return "inout";
    case idb::IdbConnectDirection::kFeedThru:
      return "feed_thru";
    case idb::IdbConnectDirection::kMax:
      return "unknown";
  }
  return "unknown";
}

auto hasOverlappingExternalPadTerminal(idb::IdbNet* idb_net) -> bool
{
  if (idb_net == nullptr) {
    return false;
  }
  auto* io_pins = idb_net->get_io_pins();
  auto* inst_pins = idb_net->get_instance_pin_list();
  if (io_pins == nullptr || inst_pins == nullptr || io_pins->get_pin_list().size() != 1U || inst_pins->get_pin_list().size() != 1U) {
    return false;
  }
  auto* external_pin = io_pins->get_pin_list().front();
  auto* pad_pin = inst_pins->get_pin_list().front();
  if (external_pin == nullptr || pad_pin == nullptr) {
    return false;
  }
  for (auto* ext_shape : external_pin->get_port_box_list()) {
    if (ext_shape == nullptr || ext_shape->get_layer() == nullptr) {
      continue;
    }
    const auto& ext_layer = ext_shape->get_layer()->get_name();
    for (const auto* ext_rect : ext_shape->get_rect_list()) {
      if (ext_rect == nullptr || ext_rect->get_width() <= 0 || ext_rect->get_height() <= 0) {
        continue;
      }
      for (auto* pad_shape : pad_pin->get_port_box_list()) {
        if (pad_shape == nullptr || pad_shape->get_layer() == nullptr || pad_shape->get_layer()->get_name() != ext_layer) {
          continue;
        }
        for (const auto* pad_rect : pad_shape->get_rect_list()) {
          if (pad_rect == nullptr || pad_rect->get_width() <= 0 || pad_rect->get_height() <= 0) {
            continue;
          }
          if (ext_rect->get_low_x() <= pad_rect->get_high_x() && pad_rect->get_low_x() <= ext_rect->get_high_x()
              && ext_rect->get_low_y() <= pad_rect->get_high_y() && pad_rect->get_low_y() <= ext_rect->get_high_y()) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

auto logIgnoreLoad(const std::string& clock_name, const Net* cts_net, idb::IdbPin* idb_pin) -> void
{
  auto* term = idb_pin == nullptr ? nullptr : idb_pin->get_term();
  CTSLOG.info(Loc::current(), "CTS clock \"", clock_name, "\": top-level IO pin \"", termName(idb_pin), "\" on net \"",
              cts_net == nullptr ? std::string{} : cts_net->get_name(), "\" (",
              directionName(term == nullptr ? idb::IdbConnectDirection::kNone : term->get_direction()),
              ") is an ignore load; it stays connected and is not a clock sink.");
}

}  // namespace

class Wrapper::CtsClockReader
{
 public:
  CtsClockReader(Wrapper& wrapper, Design& design) : _wrapper(&wrapper), _design(&design) {}

  auto readClocks(const std::vector<std::pair<std::string, std::string>>& clock_net_pairs) -> bool
  {
    auto* idb_design = findIdbDesign();
    if (idb_design == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: iDB design is null.");
      return false;
    }

    auto* idb_net_list = idb_design->get_net_list();
    if (idb_net_list == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: iDB net list is null.");
      return false;
    }

    clearClockReadData();
    for (const auto& [clock_name, clock_net_name] : clock_net_pairs) {
      auto* idb_net = findSdcClockNetOrError(clock_name, clock_net_name, idb_net_list);
      if (idb_net == nullptr || buildClockFromIdbNet(clock_name, clock_net_name, idb_net) == nullptr) {
        clearClockReadData();
        return false;
      }
    }
    return true;
  }

  auto readTraceClockTargets(const std::vector<ClockTraceClockTarget>& clock_targets) -> bool
  {
    auto* idb_design = findIdbDesign();
    if (idb_design == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: iDB design is null.");
      return false;
    }

    auto* idb_net_list = idb_design->get_net_list();
    if (idb_net_list == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: iDB net list is null.");
      return false;
    }

    clearClockReadData();
    for (const auto& clock_target : clock_targets) {
      auto* idb_net = findSdcClockNetOrError(clock_target.clock_name, clock_target.clock_net_name, idb_net_list);
      if (idb_net == nullptr) {
        clearClockReadData();
        return false;
      }
      Clock* clock = nullptr;
      if (!clock_target.terminal_net_names.empty() || !clock_target.propagation_steps.empty()) {
        clock = buildTracedClockFromTraceTarget(clock_target, idb_net);
      } else {
        clock = buildClockFromIdbNet(clock_target.clock_name, clock_target.clock_net_name, idb_net);
      }
      if (clock == nullptr) {
        clearClockReadData();
        return false;
      }
    }
    // Re-assert the model shape the trace proved, once every pin and instance has been
    // materialized: pin-level classification cannot see which stage the trace crossed,
    // and it runs again for pins outside the traced path.
    for (const auto& clock_target : clock_targets) {
      for (const auto& step : clock_target.propagation_steps) {
        if (step.kind != ClockTracePropagationKind::kClockMux && step.kind != ClockTracePropagationKind::kModeSelectedMux) {
          continue;
        }
        auto* cts_inst = _design->findInst(step.inst_name);
        if (cts_inst != nullptr && !cts_inst->is_mux()) {
          cts_inst->set_type(InstType::kMux);
        }
      }
    }
    return true;
  }

 private:
  auto clearClockReadData() -> void
  {
    _wrapper->_clock_wire_occupancy.reset();
    _wrapper->_cts2idb_inst_map.clear();
    _wrapper->_idb2cts_inst_map.clear();
    _wrapper->_cts2idb_net_map.clear();
    _wrapper->_idb2cts_net_map.clear();
    _wrapper->_cts2idb_pin_map.clear();
    _wrapper->_idb2cts_pin_map.clear();
    _design->clearClocks();
    _design->clearTopologyObjects();
  }

  auto findIdbDesign() -> idb::IdbDesign*
  {
    auto* idb_design = _wrapper->_idb_design;
    if (idb_design == nullptr && _wrapper->_idb != nullptr && _wrapper->_idb->get_def_service() != nullptr) {
      idb_design = _wrapper->_idb->get_def_service()->get_design();
      _wrapper->_idb_design = idb_design;
    }
    return idb_design;
  }

  static auto findSdcClockNetOrError(const std::string& clock_name, const std::string& clock_net_name, idb::IdbNetList* idb_net_list) -> idb::IdbNet*
  {
    auto* idb_net = idb_net_list->find_net(clock_net_name);
    if (idb_net == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": SDC-declared net \"", clock_net_name, "\" is not found in iDB.");
      return nullptr;
    }
    return idb_net;
  }

  auto buildClockFromIdbNet(const std::string& clock_name, const std::string& clock_net_name, idb::IdbNet* idb_net) -> Clock*
  {
    if (idb_net == nullptr) {
      return nullptr;
    }

    auto* clock = _design->makeClock(clock_name, clock_net_name);
    if (clock == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": failed to create CTS clock object.");
      return nullptr;
    }
    clock->set_clock_source(nullptr);
    clock->set_clock_source_net(nullptr);
    clock->clear_loads();
    clock->clearMembership();

    auto* cts_net = buildNetFromIdbNet(idb_net);
    if (cts_net == nullptr) {
      return nullptr;
    }
    cts_net->set_driver(nullptr);
    cts_net->set_loads({});
    clock->set_clock_source_net(cts_net);

    const auto idb_net_pins = collectIdbClockNetPins(*_wrapper, idb_net);
    if (idb_net_pins.driver == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": iDB net \"", clock_net_name, "\" has no resolvable driver pin.");
      return nullptr;
    }

    std::vector<idb::IdbPin*> idb_pins;
    idb_pins.reserve(idb_net_pins.loads.size() + idb_net_pins.ignore_loads.size() + 1U);
    idb_pins.push_back(idb_net_pins.driver);
    std::ranges::copy(idb_net_pins.loads, std::back_inserter(idb_pins));
    std::ranges::copy(idb_net_pins.ignore_loads, std::back_inserter(idb_pins));
    const std::unordered_set<idb::IdbPin*> ignore_pin_set(idb_net_pins.ignore_loads.begin(), idb_net_pins.ignore_loads.end());

    std::unordered_map<idb::IdbInstance*, Inst*> cts_inst_by_idb;
    cts_inst_by_idb.reserve(idb_pins.size());
    std::vector<Pin*> cts_loads;
    cts_loads.reserve(idb_net_pins.loads.size());
    std::vector<Pin*> cts_ignore_loads;
    cts_ignore_loads.reserve(idb_net_pins.ignore_loads.size());
    for (auto* idb_pin : idb_pins) {
      if (idb_pin == nullptr) {
        continue;
      }

      Inst* cts_inst = nullptr;
      if (auto* idb_inst = idb_pin->get_instance(); idb_inst != nullptr) {
        if (cts_inst_by_idb.contains(idb_inst)) {
          cts_inst = cts_inst_by_idb.at(idb_inst);
        } else {
          cts_inst = buildInstFromIdbInst(idb_inst);
          if (cts_inst == nullptr) {
            return nullptr;
          }
          cts_inst_by_idb[idb_inst] = cts_inst;
        }
      } else if (!idb_pin->is_io_pin()) {
        CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": instance pin \"", idb_pin->get_pin_name(), "\" has no iDB inst.");
        return nullptr;
      }

      auto* cts_pin = buildPinFromIdbPin(idb_pin, cts_inst);
      if (cts_pin == nullptr) {
        return nullptr;
      }
      cts_pin->set_net(cts_net);
      if (!_design->indexPin(cts_pin)) {
        CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": failed to index CTS pin \"", Design::getPinFullName(cts_pin), "\".");
        return nullptr;
      }

      if (cts_inst != nullptr) {
        cts_inst->add_pin(cts_pin);
      }
      if (idb_pin == idb_net_pins.driver) {
        clock->set_clock_source(cts_pin);
        cts_net->set_driver(cts_pin);
      } else if (ignore_pin_set.contains(idb_pin)) {
        cts_ignore_loads.push_back(cts_pin);
        logIgnoreLoad(clock_name, cts_net, idb_pin);
      } else {
        cts_loads.push_back(cts_pin);
      }
    }
    clock->set_loads(cts_loads);
    cts_net->set_loads(cts_loads);
    cts_net->set_ignore_loads(cts_ignore_loads);
    return clock;
  }

  static auto toClockPropagationKind(ClockTracePropagationKind kind) -> ClockPropagationKind
  {
    switch (kind) {
      case ClockTracePropagationKind::kBuffer:
        return ClockPropagationKind::kBuffer;
      case ClockTracePropagationKind::kInverter:
        return ClockPropagationKind::kInverter;
      case ClockTracePropagationKind::kClockGate:
        return ClockPropagationKind::kClockGate;
      case ClockTracePropagationKind::kIoPad:
        return ClockPropagationKind::kIoPad;
      case ClockTracePropagationKind::kClockMux:
      case ClockTracePropagationKind::kModeSelectedMux:
        return ClockPropagationKind::kClockMux;
    }
    return ClockPropagationKind::kBuffer;
  }

  auto materializeTracedNet(idb::IdbNetList* idb_net_list, const std::string& net_name, std::unordered_map<std::string, Net*>& cts_net_by_name) -> Net*
  {
    if (const auto iter = cts_net_by_name.find(net_name); iter != cts_net_by_name.end()) {
      return iter->second;
    }
    auto* idb_net = idb_net_list->find_net(net_name);
    auto* cts_net = buildNetFromIdbNet(idb_net);
    if (cts_net != nullptr) {
      cts_net->set_driver(nullptr);
      cts_net->set_loads({});
      cts_net_by_name.emplace(net_name, cts_net);
    }
    return cts_net;
  }

  auto materializeTracedPin(idb::IdbPin* idb_pin) -> Pin*
  {
    if (idb_pin == nullptr) {
      return nullptr;
    }
    Inst* cts_inst = nullptr;
    if (auto* idb_inst = idb_pin->get_instance(); idb_inst != nullptr) {
      cts_inst = buildInstFromIdbInst(idb_inst);
      if (cts_inst == nullptr) {
        return nullptr;
      }
    } else if (!idb_pin->is_io_pin()) {
      return nullptr;
    }
    auto* cts_pin = buildOrFindPinFromIdbPin(idb_pin, cts_inst);
    if (cts_pin != nullptr && cts_inst != nullptr) {
      cts_inst->add_pin(cts_pin);
    }
    return cts_pin;
  }

  auto populateTracedClockSource(Clock* clock, const std::string& clock_name, idb::IdbNetList* idb_net_list, idb::IdbNet* source_idb_net,
                                 std::unordered_map<std::string, Net*>& cts_net_by_name) -> Net*
  {
    auto* source_cts_net = materializeTracedNet(idb_net_list, source_idb_net->get_net_name(), cts_net_by_name);
    const auto source_pins = collectIdbClockNetPins(*_wrapper, source_idb_net);
    auto* source_pin = materializeTracedPin(source_pins.driver);
    if (source_cts_net == nullptr || source_pin == nullptr) {
      return nullptr;
    }
    source_pin->set_net(source_cts_net);
    source_cts_net->set_driver(source_pin);
    clock->set_clock_source(source_pin);
    clock->set_clock_source_net(source_cts_net);
    for (auto* idb_ignore_pin : source_pins.ignore_loads) {
      if (!attachIgnoreLoad(clock_name, source_cts_net, idb_ignore_pin)) {
        return nullptr;
      }
    }
    return source_cts_net;
  }

  auto addTracedPropagationSteps(Clock* clock, const ClockTraceClockTarget& clock_target, Net* source_cts_net, idb::IdbNetList* idb_net_list,
                                 std::unordered_map<std::string, Net*>& cts_net_by_name, std::unordered_set<Pin*>& explicit_inputs,
                                 std::unordered_set<const Inst*>& mode_selected_muxes) -> bool
  {
    for (const auto& step : clock_target.propagation_steps) {
      auto* idb_inst = findIdbInstOrError(clock_target.clock_name, step.inst_name);
      auto* input_idb_pin = findIdbInstPinOrError(clock_target.clock_name, idb_inst, step.input_pin_name);
      auto* output_idb_pin = findIdbInstPinOrError(clock_target.clock_name, idb_inst, step.output_pin_name);
      if ((!step.clock_name.empty() && step.clock_name != clock_target.clock_name) || idb_inst == nullptr || input_idb_pin == nullptr
          || output_idb_pin == nullptr || input_idb_pin->get_net() == nullptr || output_idb_pin->get_net() == nullptr
          || input_idb_pin->get_net()->get_net_name() != step.input_net_name || output_idb_pin->get_net()->get_net_name() != step.output_net_name) {
        CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_target.clock_name,
                    "\": propagation trace evidence no longer matches iDB for inst \"", step.inst_name, "\".");
        return false;
      }
      auto* input_net = materializeTracedNet(idb_net_list, step.input_net_name, cts_net_by_name);
      auto* output_net = materializeTracedNet(idb_net_list, step.output_net_name, cts_net_by_name);
      auto* input_pin = materializeTracedPin(input_idb_pin);
      auto* output_pin = materializeTracedPin(output_idb_pin);
      auto* cts_inst = _design->findInst(step.inst_name);
      if (input_net == nullptr || output_net == nullptr || input_pin == nullptr || output_pin == nullptr || cts_inst == nullptr) {
        return false;
      }
      const bool mode_selected_mux = step.kind == ClockTracePropagationKind::kModeSelectedMux;
      if (mode_selected_mux) {
        mode_selected_muxes.insert(cts_inst);
      }
      if (step.kind == ClockTracePropagationKind::kClockMux || mode_selected_mux || step.kind == ClockTracePropagationKind::kIoPad) {
        // LEF marks a pad's PAD pin bidirectional, and an undecidable-select stage is not
        // classified as a mux by liberty alone. The trace step is the evidence for how
        // this instance takes part in the clock network, so it decides the model shape.
        if (step.kind == ClockTracePropagationKind::kIoPad) {
          input_pin->set_type(PinType::kIn);
        } else if (!cts_inst->is_mux()) {
          cts_inst->set_type(InstType::kMux);
        }
      }
      input_pin->set_net(input_net);
      output_pin->set_net(output_net);
      input_net->add_load(input_pin);
      if (output_net->get_driver() != nullptr && output_net->get_driver() != output_pin) {
        return false;
      }
      output_net->set_driver(output_pin);
      explicit_inputs.insert(input_pin);
      if (input_net != source_cts_net) {
        clock->add_net(input_net);
      }
      if (output_net != source_cts_net) {
        clock->add_net(output_net);
      }
      const auto kind = toClockPropagationKind(step.kind);
      const auto arc_status = clock->addPropagationArc({.inst = cts_inst,
                                                        .input_pin = input_pin,
                                                        .output_pin = output_pin,
                                                        .kind = kind,
                                                        .origin = ClockPropagationOrigin::kTracedInput,
                                                        .path_buffer_weight = kind == ClockPropagationKind::kClockGate ? 0 : 1,
                                                        .mode_selected_mux = mode_selected_mux});
      if (!arc_status.ok()) {
        CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_target.clock_name, "\": ", arc_status.message, ".");
        return false;
      }
    }
    return true;
  }

  auto populateTracedTerminalNets(Clock* clock, const ClockTraceClockTarget& clock_target, Net* source_cts_net, idb::IdbNetList* idb_net_list,
                                  std::unordered_map<std::string, Net*>& cts_net_by_name, const std::unordered_set<Pin*>& explicit_inputs,
                                  const std::unordered_set<const Inst*>& mode_selected_muxes) -> bool
  {
    std::vector<Pin*> terminal_loads;
    for (const auto& terminal_net_name : clock_target.terminal_net_names) {
      auto* idb_net = idb_net_list->find_net(terminal_net_name);
      auto* cts_net = materializeTracedNet(idb_net_list, terminal_net_name, cts_net_by_name);
      if (idb_net == nullptr || cts_net == nullptr) {
        return false;
      }
      const auto pins = collectIdbClockNetPins(*_wrapper, idb_net);
      auto* driver = materializeTracedPin(pins.driver);
      if (driver == nullptr || (cts_net->get_driver() != nullptr && cts_net->get_driver() != driver)) {
        return false;
      }
      driver->set_net(cts_net);
      cts_net->set_driver(driver);
      for (auto* idb_load : pins.loads) {
        auto* load = materializeTracedPin(idb_load);
        if (load == nullptr) {
          return false;
        }
        load->set_net(cts_net);
        cts_net->add_load(load);
        // An unselected mux input still loads its physical net.
        if ((!explicit_inputs.contains(load) && !mode_selected_muxes.contains(load->get_inst()))
            || (load->get_inst() != nullptr && load->get_inst()->is_clock_gate())) {
          terminal_loads.push_back(load);
        }
      }
      for (auto* idb_ignore_pin : pins.ignore_loads) {
        if (!attachIgnoreLoad(clock_target.clock_name, cts_net, idb_ignore_pin)) {
          return false;
        }
      }
      if (cts_net != source_cts_net) {
        clock->add_net(cts_net);
      }
    }
    clock->set_loads(terminal_loads);
    return true;
  }

  auto buildTracedClockFromTraceTarget(const ClockTraceClockTarget& clock_target, idb::IdbNet* source_idb_net) -> Clock*
  {
    if (source_idb_net == nullptr || clock_target.terminal_net_names.empty()) {
      return nullptr;
    }

    auto* clock = _design->makeClock(clock_target.clock_name, clock_target.clock_net_name);
    if (clock == nullptr) {
      return nullptr;
    }
    clock->set_clock_source(nullptr);
    clock->set_clock_source_net(nullptr);
    clock->clear_loads();
    clock->clearMembership();

    auto* idb_design = findIdbDesign();
    auto* idb_net_list = idb_design == nullptr ? nullptr : idb_design->get_net_list();
    if (idb_net_list == nullptr) {
      return nullptr;
    }

    std::unordered_map<std::string, Net*> cts_net_by_name;
    auto* source_cts_net = populateTracedClockSource(clock, clock_target.clock_name, idb_net_list, source_idb_net, cts_net_by_name);
    if (source_cts_net == nullptr) {
      return nullptr;
    }

    std::unordered_set<Pin*> explicit_inputs;
    std::unordered_set<const Inst*> mode_selected_muxes;
    if (!addTracedPropagationSteps(clock, clock_target, source_cts_net, idb_net_list, cts_net_by_name, explicit_inputs, mode_selected_muxes)) {
      return nullptr;
    }
    if (!populateTracedTerminalNets(clock, clock_target, source_cts_net, idb_net_list, cts_net_by_name, explicit_inputs, mode_selected_muxes)) {
      return nullptr;
    }
    return clock;
  }

  auto buildInstFromIdbInst(idb::IdbInstance* idb_inst) -> Inst*
  {
    if (idb_inst == nullptr) {
      return nullptr;
    }
    auto* cell_master = idb_inst->get_cell_master();
    auto* coord = idb_inst->get_coordinate();
    if (cell_master == nullptr || coord == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: iDB inst \"", idb_inst->get_name(), "\" is missing required cell master or coordinate.");
      return nullptr;
    }

    const auto inst_name = idb_inst->get_name();
    auto* cts_inst = _design->makeInst(inst_name);
    if (cts_inst == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: failed to create CTS inst \"", inst_name, "\".");
      return nullptr;
    }
    cts_inst->set_name(inst_name);
    cts_inst->set_cell_master(cell_master->get_name());
    const auto classification = classifyCtsInstFromIdbInst(*_wrapper, idb_inst);
    cts_inst->set_type(classification.type);
    cts_inst->set_location(Wrapper::idbToCts(*coord));
    // Mirror the DEF's placement status so later passes can tell a cell they may move from one they
    // may not. A status with no CTS counterpart maps to kUnknown, and every caller treats that as
    // "not editable", so an unrecognised status can never be mistaken for a free one.
    cts_inst->set_placement_status(toCtsPlacementStatus(idb_inst->get_status()));
    bindIdbInst(idb_inst, cts_inst);
    return cts_inst;
  }

  // DEF placement status, mirrored into the CTS instance. kNone and kMax have no counterpart: they
  // mean the design never resolved the instance, which is not the same as leaving it free.
  static auto toCtsPlacementStatus(idb::IdbPlacementStatus status) -> PlacementStatus
  {
    switch (status) {
      case idb::IdbPlacementStatus::kFixed:
        return PlacementStatus::kFixed;
      case idb::IdbPlacementStatus::kCover:
        return PlacementStatus::kCover;
      case idb::IdbPlacementStatus::kPlaced:
        return PlacementStatus::kPlaced;
      case idb::IdbPlacementStatus::kUnplaced:
        return PlacementStatus::kUnplaced;
      default:
        return PlacementStatus::kUnknown;
    }
  }

  auto buildOrFindPinFromIdbPin(idb::IdbPin* idb_pin, Inst* cts_inst) -> Pin*
  {
    if (idb_pin == nullptr) {
      return nullptr;
    }
    if (_wrapper->_idb2cts_pin_map.contains(idb_pin)) {
      return _wrapper->_idb2cts_pin_map.at(idb_pin);
    }
    const auto pin_full_name = ctsPinFullName(idb_pin, cts_inst);
    if (!pin_full_name.empty()) {
      auto* existing_pin = _design->findPin(pin_full_name);
      if (existing_pin != nullptr) {
        bindIdbPin(idb_pin, existing_pin);
        return existing_pin;
      }
    }
    auto* cts_pin = buildPinFromIdbPin(idb_pin, cts_inst);
    if (cts_pin == nullptr) {
      return nullptr;
    }
    if (!_design->indexPin(cts_pin)) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: failed to index CTS pin \"", Design::getPinFullName(cts_pin), "\".");
      return nullptr;
    }
    return cts_pin;
  }

  auto buildPinFromIdbPin(idb::IdbPin* idb_pin, Inst* cts_inst) -> Pin*
  {
    if (idb_pin == nullptr) {
      return nullptr;
    }
    auto* idb_term = idb_pin->get_term();
    auto* avg_coord = idb_pin->get_average_coordinate();
    if (idb_term == nullptr || avg_coord == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: iDB pin \"", idb_pin->get_pin_name(), "\" is missing required term or average coordinate.");
      return nullptr;
    }

    const auto pin_name = idb_term->get_name();
    const auto pin_full_name = cts_inst == nullptr ? pin_name : cts_inst->get_name() + "/" + pin_name;
    if (_design->findPin(pin_full_name) != nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: duplicate CTS pin \"", pin_full_name, "\".");
      return nullptr;
    }

    auto* cts_pin = _design->makePin(pin_name);
    if (cts_pin == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: failed to create CTS pin \"", pin_full_name, "\".");
      return nullptr;
    }
    cts_pin->set_name(pin_name);
    cts_pin->set_type(cts_inst != nullptr && cts_inst->is_clock_gate() && isLibertyClockGateOutput(*_wrapper, idb_pin)
                          ? PinType::kOut
                          : convertIdbPinType(idb_term->get_type(), idb_term->get_direction()));
    cts_pin->set_location(Wrapper::idbToCts(*avg_coord));
    cts_pin->set_inst(cts_inst);
    cts_pin->set_io(idb_pin->is_io_pin());
    bindIdbPin(idb_pin, cts_pin);
    return cts_pin;
  }

  auto attachIgnoreLoad(const std::string& clock_name, Net* cts_net, idb::IdbPin* idb_pin) -> bool
  {
    if (cts_net == nullptr || idb_pin == nullptr) {
      return false;
    }
    auto* cts_pin = buildOrFindPinFromIdbPin(idb_pin, nullptr);
    if (cts_pin == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": cannot materialize ignore load \"", termName(idb_pin), "\" on net \"",
                  cts_net->get_name(), "\".");
      return false;
    }
    cts_pin->set_net(cts_net);
    if (std::ranges::find(cts_net->get_ignore_loads(), cts_pin) == cts_net->get_ignore_loads().end()) {
      cts_net->add_ignore_load(cts_pin);
      logIgnoreLoad(clock_name, cts_net, idb_pin);
    }
    return true;
  }

  auto findIdbInstOrError(const std::string& clock_name, const std::string& inst_name) -> idb::IdbInstance*
  {
    auto* idb_design = findIdbDesign();
    auto* inst_list = idb_design == nullptr ? nullptr : idb_design->get_instance_list();
    auto* idb_inst = inst_list == nullptr ? nullptr : inst_list->find_instance(inst_name);
    if (idb_inst == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": trace propagation inst \"", inst_name, "\" is not found in iDB.");
      return nullptr;
    }
    return idb_inst;
  }

  static auto findIdbInstPinOrError(const std::string& clock_name, idb::IdbInstance* idb_inst, const std::string& pin_name) -> idb::IdbPin*
  {
    auto* idb_pin = idb_inst == nullptr ? nullptr : idb_inst->get_pin_by_term(pin_name);
    if (idb_pin == nullptr && idb_inst != nullptr && idb_inst->get_pin_list() != nullptr) {
      for (auto* candidate_pin : idb_inst->get_pin_list()->get_pin_list()) {
        if (candidate_pin != nullptr && candidate_pin->get_pin_name() == pin_name) {
          idb_pin = candidate_pin;
          break;
        }
      }
    }
    if (idb_pin == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed for clock \"", clock_name, "\": trace propagation pin \"", pin_name, "\" is not found in iDB inst \"",
                  (idb_inst == nullptr ? "" : idb_inst->get_name()), "\".");
    }
    return idb_pin;
  }

  auto buildNetFromIdbNet(idb::IdbNet* idb_net) -> Net*
  {
    if (idb_net == nullptr) {
      return nullptr;
    }
    auto* cts_net = _design->makeNet(idb_net->get_net_name());
    if (cts_net == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS clock read failed: failed to create CTS net \"", idb_net->get_net_name(), "\".");
      return nullptr;
    }
    cts_net->set_name(idb_net->get_net_name());
    cts_net->set_external_pad_terminal_overlap(hasOverlappingExternalPadTerminal(idb_net));
    bindIdbNet(idb_net, cts_net);
    return cts_net;
  }

  auto bindIdbPin(idb::IdbPin* idb_pin, Pin* cts_pin) -> void { _wrapper->crossRef(idb_pin, cts_pin); }
  auto bindIdbInst(idb::IdbInstance* idb_inst, Inst* cts_inst) -> void { _wrapper->crossRef(idb_inst, cts_inst); }
  auto bindIdbNet(idb::IdbNet* idb_net, Net* cts_net) -> void { _wrapper->crossRef(idb_net, cts_net); }

  Wrapper* _wrapper = nullptr;
  Design* _design = nullptr;
};

auto Wrapper::readClocks(Design& design, const std::vector<std::pair<std::string, std::string>>& clock_net_pairs) -> bool
{
  return CtsClockReader(*this, design).readClocks(clock_net_pairs);
}

auto Wrapper::readTraceClockTargets(Design& design, const std::vector<ClockTraceClockTarget>& clock_targets) -> bool
{
  return CtsClockReader(*this, design).readTraceClockTargets(clock_targets);
}

}  // namespace icts
