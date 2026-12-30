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
 * @file ClockTracePins.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Pin, liberty, and transition helpers for SDC clock tracing.
 */

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ClockTrace.hh"
#include "Lib.hh"
#include "SDCClockTraceAlgorithm.hh"
#include "TimingConstraints.hh"

namespace icts::clock_trace {

auto NetName(const TraceNet* net) -> std::string
{
  return net == nullptr ? std::string{} : net->name;
}

auto TermName(const TracePin* pin) -> std::string
{
  if (pin == nullptr) {
    return {};
  }
  return pin->name;
}

auto PinFullName(const TracePin* pin) -> std::string
{
  if (pin == nullptr) {
    return {};
  }
  auto* inst = pin->instance;
  if (inst == nullptr) {
    return TermName(pin);
  }
  return inst->name + "/" + TermName(pin);
}

auto PinDisplayName(const TracePin* pin) -> std::string
{
  if (pin == nullptr) {
    return {};
  }
  const auto full_name = PinFullName(pin);
  return full_name.empty() ? pin->name : full_name;
}

auto CollectNetPins(const TraceNet* net) -> NetPins
{
  NetPins net_pins;
  if (net == nullptr) {
    return net_pins;
  }

  net_pins.all_pins.assign(net->pins.begin(), net->pins.end());
  std::vector<const TracePin*> driver_candidates;
  for (auto* pin : net_pins.all_pins) {
    if (!pin->isPort() && pin->direction == TraceDirection::kOutput) {
      driver_candidates.push_back(pin);
    }
  }
  if (driver_candidates.empty()) {
    for (auto* pin : net_pins.all_pins) {
      if (pin->isPort() && pin->direction == TraceDirection::kInput) {
        driver_candidates.push_back(pin);
      }
    }
  }

  net_pins.driver = driver_candidates.size() == 1U ? driver_candidates.front() : nullptr;
  for (auto* pin : net_pins.all_pins) {
    if (pin != net_pins.driver) {
      net_pins.loads.push_back(pin);
    }
  }
  return net_pins;
}

auto IsInputLike(const TracePin* pin) -> bool
{
  return pin && (pin->direction == TraceDirection::kInput || pin->direction == TraceDirection::kInOut);
}

auto IsOutputLike(const TracePin* pin) -> bool
{
  return pin && (pin->direction == TraceDirection::kOutput || pin->direction == TraceDirection::kInOut);
}

auto FindLibCell(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceInstance* inst) -> eccdb::LibCell*
{
  return inst && liberty_cell_lookup ? liberty_cell_lookup(inst->master) : nullptr;
}

auto FindLibPort(eccdb::LibCell* lib_cell, const TracePin* pin) -> eccdb::LibPort*
{
  if (lib_cell == nullptr || pin == nullptr) {
    return nullptr;
  }
  const auto port_name = TermName(pin);
  if (port_name.empty()) {
    return nullptr;
  }
  return lib_cell->get_cell_port_or_port_bus(port_name.c_str());
}

auto IsSequentialCell(const TraceInstance* inst, eccdb::LibCell* lib_cell) -> bool
{
  if (lib_cell != nullptr && lib_cell->isSequentialCell()) {
    return !lib_cell->isICG();
  }
  return inst != nullptr && inst->sequential && (lib_cell == nullptr || !lib_cell->isICG());
}

auto IsClockSinkPin(const TracePin* pin, eccdb::LibCell* lib_cell) -> bool
{
  if (pin == nullptr || pin->isPort() || !IsInputLike(pin)) {
    return false;
  }
  if (lib_cell && lib_cell->isICG())
    return false;
  auto* port = FindLibPort(lib_cell, pin);
  return IsSequentialCell(pin->instance, lib_cell) && (pin->clock || (port && port->isClock()));
}

auto IsMacroClockSinkPin(const TracePin* pin, eccdb::LibCell* lib_cell) -> bool
{
  if (pin == nullptr || pin->isPort() || !IsInputLike(pin)) {
    return false;
  }
  auto* inst = pin->instance;
  auto* port = FindLibPort(lib_cell, pin);
  if (!inst || !inst->macro) {
    return false;
  }
  if (pin->clock || (port && port->isClock())) {
    return true;
  }
  const auto pin_name = TermName(pin);
  if (lib_cell == nullptr || pin_name.empty()) {
    return false;
  }
  for (const auto& arc_set : lib_cell->get_cell_arcs()) {
    if (arc_set == nullptr) {
      continue;
    }
    for (const auto& arc_holder : arc_set->get_arcs()) {
      auto* arc = arc_holder.get();
      if (arc == nullptr || arc->isDisableArc() != 0U || std::string(arc->get_src_port()) != pin_name) {
        continue;
      }
      const auto type = arc->get_timing_type();
      if (type == eccdb::LibArc::TimingType::kRisingEdge || type == eccdb::LibArc::TimingType::kFallingEdge || arc->isCheckArc() != 0U) {
        return true;
      }
    }
  }
  return false;
}

auto CountDirectClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> ClockSinkStats
{
  ClockSinkStats stats;
  const auto net_pins = CollectNetPins(net);
  for (auto* load_pin : net_pins.loads) {
    auto* inst = load_pin == nullptr ? nullptr : load_pin->instance;
    auto* lib_cell = FindLibCell(liberty_cell_lookup, inst);
    if (IsClockSinkPin(load_pin, lib_cell)) {
      ++stats.sequential_clock_sinks;
    } else if (IsMacroClockSinkPin(load_pin, lib_cell)) {
      ++stats.macro_clock_sinks;
    }
  }
  return stats;
}

auto CountDirectClockSinksForOwnership(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> ClockSinkStats
{
  ClockSinkStats stats;
  if (!net)
    return stats;
  for (auto* pin : net->pins) {
    if (pin->isPort())
      continue;
    auto* inst = pin == nullptr ? nullptr : pin->instance;
    auto* lib_cell = FindLibCell(liberty_cell_lookup, inst);
    if (IsClockSinkPin(pin, lib_cell)) {
      ++stats.sequential_clock_sinks;
    } else if (IsMacroClockSinkPin(pin, lib_cell)) {
      ++stats.macro_clock_sinks;
    }
  }
  return stats;
}

auto IsClockTarget(const ClockSinkStats& stats) -> bool
{
  return stats.sequential_clock_sinks > 0U || stats.macro_clock_sinks > 0U;
}

auto TargetKind(const ClockSinkStats& stats) -> std::string
{
  if (stats.sequential_clock_sinks > 0U && stats.macro_clock_sinks > 0U) {
    return "sequential_ck+macro_clock";
  }
  if (stats.sequential_clock_sinks > 0U) {
    return "sequential_ck";
  }
  if (stats.macro_clock_sinks > 0U) {
    return "macro_clock";
  }
  return "trace_through";
}

auto ClockKindName(const SdcClockDecl& clock) -> std::string
{
  return clock.kind == SdcClockDecl::Kind::kGenerated ? "generated" : "primary";
}

auto MasterClockName(const SdcClockDecl& clock) -> std::string
{
  if (clock.kind == SdcClockDecl::Kind::kGenerated) {
    return clock.master_clock_name.empty() ? "n/a" : clock.master_clock_name;
  }
  return "self";
}

auto DominanceForRecord(const ClockTraceRecord& record, const std::string& clock_kind) -> std::string
{
  if (record.status == "ambiguous") {
    return "ambiguous_sdc_ownership";
  }
  if (record.target_kind == "generated_clock_boundary") {
    return "blocked_by_generated_clock";
  }
  if (record.status == "skipped") {
    return "no_netlist_source";
  }
  if (record.status == "rejected") {
    return "no_physical_dominance";
  }
  if (clock_kind == "generated") {
    return "owned_by_generated_clock";
  }
  if (clock_kind == "primary") {
    return "owned_by_primary_clock";
  }
  return "undetermined";
}

auto ResolveInstPinByLibPort(const TraceInstance* inst, eccdb::LibPort* lib_port) -> const TracePin*
{
  if (inst == nullptr || lib_port == nullptr) {
    return nullptr;
  }
  const std::string port_name = lib_port->get_port_name();
  for (auto* pin : inst->pins) {
    if (pin == nullptr) {
      continue;
    }
    if (TermName(pin) == port_name) {
      return pin;
    }
  }
  return nullptr;
}

}  // namespace icts::clock_trace
