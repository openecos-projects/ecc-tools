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
 * @file ClockCellPolicyRuntime.cc @brief Runtime Liberty candidate enumeration. */
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>

#include "ClockCellPolicy.hh"
#include "config/Config.hh"
#include "io/Wrapper.hh"
#include "liberty/Lib.hh"

namespace icts {
namespace {

constexpr unsigned kSlewBisectionIterations = 24U;

auto roleOf(idb::LibCell& cell) -> std::optional<ClockCellRole>
{
  if (cell.isBuffer()) {
    return ClockCellRole::kBuffer;
  }
  if (cell.isInverter()) {
    return ClockCellRole::kInverter;
  }
  if (cell.isICG() || cell.get_is_clock_gating_integrated_cell()) {
    return ClockCellRole::kClockGate;
  }
  if (std::ranges::any_of(cell.get_cell_ports(),
                          [](const auto& port) -> bool { return port != nullptr && (port->get_clock_gate_clock_pin() || port->get_clock_gate_out_pin()); })) {
    return ClockCellRole::kClockGate;
  }
  return std::nullopt;
}

auto familyKey(idb::LibCell& cell, ClockCellRole role) -> std::string
{
  std::map<std::string, std::string> ports;
  for (const auto& port : cell.get_cell_ports()) {
    if (port == nullptr) {
      continue;
    }
    std::ostringstream value;
    value << static_cast<int>(port->get_port_type()) << ':' << port->get_clock_gate_clock_pin() << ':' << port->get_clock_gate_enable_pin() << ':'
          << port->get_clock_gate_test_pin() << ':' << port->get_clock_gate_out_pin() << ':' << port->get_func_expr_str();
    ports.emplace(port->get_port_name(), value.str());
  }
  std::ostringstream key;
  key << static_cast<int>(role) << '|' << cell.get_cell_footprint();
  for (const auto& [name, value] : ports) {
    key << '|' << name << '=' << value;
  }
  return key.str();
}

auto policyConfig(const Config& config) -> ClockCellPolicyConfig
{
  const auto toSet = [](const auto& values) -> std::set<std::string> { return std::set<std::string>(values.begin(), values.end()); };
  return {.clock_buffer_types = toSet(config.get_clock_buffer_types()),
          .clock_inverter_types = toSet(config.get_clock_inverter_types()),
          .clock_gate_types = toSet(config.get_clock_gate_types()),
          .vt_class_order = config.get_vt_class_order()};
}

auto leakageOf(idb::LibCell& cell) -> double
{
  if (cell.has_cell_leakage_power()) {
    return cell.get_cell_leakage_power();
  }
  double leakage = 0.0;
  for (auto* power : cell.getLeakagePowerList()) {
    if (power != nullptr && power->get_when().empty() && std::isfinite(power->get_value())) {
      leakage += power->get_value();
    }
  }
  return leakage;
}

struct TimingCharacterization
{
  std::array<double, 2U> delay{};
  std::array<double, 2U> slew{};
};

auto characterizeTiming(idb::LibCell& cell, std::string_view input_port, std::string_view output_port, std::optional<double> load, double input_slew)
    -> TimingCharacterization
{
  TimingCharacterization result;
  if (input_port.empty() || output_port.empty()) {
    return result;
  }
  const auto arcs = cell.findLibertyArcSet(std::string(input_port).c_str(), std::string(output_port).c_str());
  if (!arcs.has_value() || !std::ranges::any_of((*arcs)->get_arcs(), [](const auto& arc) -> bool { return arc != nullptr && arc->isDelayArc() != 0U; })) {
    return result;
  }
  if (!load.has_value()) {
    return result;
  }
  const auto sample = [&](idb::TransType transition, bool output_slew) -> double {
    double value = 0.0;
    for (const auto& arc : (*arcs)->get_arcs()) {
      if (arc != nullptr && arc->isDelayArc() != 0U) {
        value = std::max(value, output_slew ? arc->getSlewNs(transition, input_slew, *load) : arc->getDelayOrConstrainCheckNs(transition, input_slew, *load));
      }
    }
    return value;
  };
  result.delay = {sample(idb::TransType::kRise, false), sample(idb::TransType::kFall, false)};
  result.slew = {sample(idb::TransType::kRise, true), sample(idb::TransType::kFall, true)};
  return result;
}

struct CellPorts
{
  double input_cap = 0.0;
  std::string input;
  std::string output;
};

auto selectPorts(idb::LibCell& cell) -> CellPorts
{
  CellPorts result;
  for (const auto& port : cell.get_cell_ports()) {
    if (port == nullptr) {
      continue;
    }
    if (port->isInput() != 0U && port->has_port_cap()) {
      result.input_cap = std::max(result.input_cap, port->get_port_cap());
      if (result.input.empty() || port->get_clock_gate_clock_pin()) {
        result.input = port->get_port_name();
      }
    }
    if (port->isOutput() != 0U) {
      if (result.output.empty()) {
        result.output = port->get_port_name();
      }
    }
  }
  return result;
}

auto effectiveDrive(Wrapper& wrapper, const Config& config, const std::string& name, idb::LibCell& cell, const CellPorts& ports,
                    std::optional<double> raw_drive) -> std::optional<double>
{
  if (!raw_drive.has_value() || ports.input.empty() || ports.output.empty()) {
    return raw_drive;
  }
  const double input_slew = std::max(
      0.001, std::min(config.get_root_input_slew(), wrapper.queryLibertyElectricalPin(name, ports.input).max_slew_ns.value_or(config.get_root_input_slew())));
  const double slew_limit = std::max(0.001, std::min(config.get_max_buf_tran(), config.get_max_sink_tran()));
  double low = 0.0;
  double high = *raw_drive;
  for (unsigned iteration = 0U; iteration < kSlewBisectionIterations; ++iteration) {
    const double probe = (low + high) * 0.5;
    const auto probe_timing = characterizeTiming(cell, ports.input, ports.output, probe, input_slew);
    if (std::ranges::all_of(probe_timing.slew, [slew_limit](double value) -> bool { return value <= slew_limit; })) {
      low = probe;
    } else {
      high = probe;
    }
  }
  return low;
}

auto makeCandidate(Wrapper& wrapper, const Config& config, const std::string& name, idb::LibCell& cell, ClockCellRole role) -> ClockCellCandidate
{
  const auto ports = selectPorts(cell);
  auto raw_drive = wrapper.queryCellOutPinCapTableAxisMax(name);
  if (!raw_drive.has_value() && !ports.output.empty()) {
    raw_drive = wrapper.queryLibertyElectricalPin(name, ports.output).max_cap_pf;
  }
  const auto drive = effectiveDrive(wrapper, config, name, cell, ports, raw_drive);
  const auto input_slew = std::max(
      0.001, std::min(config.get_root_input_slew(), wrapper.queryLibertyElectricalPin(name, ports.input).max_slew_ns.value_or(config.get_root_input_slew())));
  const auto timing = characterizeTiming(cell, ports.input, ports.output, drive, input_slew);
  const auto& delay = timing.delay;
  const auto& slew = timing.slew;
  const bool characterized = drive.has_value() && cell.get_cell_area() > 0.0 && std::ranges::all_of(delay, [](double value) -> bool { return value > 0.0; })
                             && std::ranges::all_of(slew, [](double value) -> bool { return value > 0.0; });
  return {.name = name,
          .family_key = familyKey(cell, role),
          .source_class = cell.get_threshold_voltage_group(),
          .threshold_voltage_group = cell.get_threshold_voltage_group(),
          .role = role,
          .metrics = {.drive_limit = drive.value_or(0.0),
                      .delay_ns = delay,
                      .slew_ns = slew,
                      .input_pin_cap_pf = ports.input_cap,
                      .area_um2 = cell.get_cell_area(),
                      .leakage = leakageOf(cell),
                      .characterized = characterized},
          .dont_use = cell.isDontUse() != 0U};
}

}  // namespace

auto BuildClockCellPolicy(Wrapper& wrapper, const Config& config) -> ClockCellPolicyResult
{
  std::vector<ClockCellCandidate> candidates;
  for (const auto& name : wrapper.getClockLibertyMasters(config)) {
    auto* cell = wrapper.findLibertyCell(name);
    if (cell == nullptr) {
      continue;
    }
    const auto role = roleOf(*cell);
    if (role.has_value()) {
      candidates.push_back(makeCandidate(wrapper, config, name, *cell, *role));
    }
  }
  return ClockCellPolicy::build(candidates, policyConfig(config));
}

}  // namespace icts
