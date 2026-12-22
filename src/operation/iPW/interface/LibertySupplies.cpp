// SPDX-License-Identifier: MulanPSL-2.0
#include "LibertySupplies.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "Lib.hh"
#include "TimingCell.hpp"

namespace ipw {

void wrapLibertySupplies(TimingCell& cell, idb::LibCell& raw_cell)
{
  auto& library = *raw_cell.get_owner_lib();
  const std::string context = "Liberty supplies for " + std::string(raw_cell.get_cell_name()) + ": ";
  std::string unit = library.get_voltage_unit_name().value_or("1V");
  std::size_t suffix = 0;
  double scale = std::stod(unit, &suffix);
  if (unit.substr(suffix) == "mV") {
    scale *= 1E-3;
  } else if (unit.substr(suffix) != "V") {
    throw std::runtime_error(context + "unsupported voltage_unit " + unit);
  }
  if (!std::isfinite(scale) || scale <= 0.0) {
    throw std::runtime_error(context + "invalid voltage_unit " + unit);
  }
  cell.set_nom_voltage(library.get_nom_voltage() * scale);
  auto& pins = raw_cell.get_supply_pins();
  std::set<std::string> power_pins;
  std::set<std::string> ground_pins;
  std::set<std::string> return_ground_pins;
  for (const auto& [name, pin] : pins) {
    if (pin.pg_type.ends_with("_power") || pin.pg_type == "nwell") {
      power_pins.insert(name);
    } else if (pin.pg_type.ends_with("_ground")) {
      ground_pins.insert(name);
      return_ground_pins.insert(name);
    } else if (pin.pg_type == "pwell") {
      ground_pins.insert(name);
    }
  }
  cell.get_ground_pins() = ground_pins;
  if (pins.empty()) {
    return;  // Legacy single-supply libraries and extracted macro models.
  }
  std::map<std::string, std::set<std::string>> returns;
  auto add_port = [&](idb::LibPort& port) {
    const auto& power = port.get_related_power_pin();
    const auto& ground = port.get_related_ground_pin();
    if (!power.empty() && !power_pins.contains(power)) {
      throw std::runtime_error(context + "unknown related_power_pin " + power);
    }
    if (!ground.empty() && !ground_pins.contains(ground)) {
      throw std::runtime_error(context + "unknown related_ground_pin " + ground);
    }
    const std::string resolved_power = !power.empty() ? power : (power_pins.size() == 1 ? *power_pins.begin() : std::string{});
    if (!resolved_power.empty() && !ground.empty()) {
      returns[resolved_power].insert(ground);
    }
  };
  for (auto& port : raw_cell.get_cell_ports()) {
    add_port(*port);
  }
  for (auto& bus : raw_cell.get_cell_buses()) {
    for (auto& port : bus->get_ports()) {
      add_port(*port);
    }
  }
  for (const auto& name : power_pins) {
    auto voltage = library.get_voltage_map().find(pins.at(name).voltage_name);
    double volts = cell.get_nom_voltage();
    if (voltage != library.get_voltage_map().end()) {
      volts = voltage->second * scale;
    } else if (power_pins.size() != 1 || !library.get_voltage_map().empty()) {
      throw std::runtime_error(context + "missing voltage_map for " + name);
    }
    if (!std::isfinite(volts) || volts <= 0.0) {
      throw std::runtime_error(context + "invalid supply voltage for " + name);
    }
    auto& candidates = returns[name];
    if (candidates.size() > 1) {
      std::string joined;
      for (const auto& candidate : candidates) {
        if (!joined.empty()) {
          joined += ", ";
        }
        joined += candidate;
      }
      throw std::runtime_error(context + "conflicting related_ground_pin values for " + name + " (" + joined + ")");
    }
    if (candidates.empty() && return_ground_pins.size() == 1) {
      candidates = return_ground_pins;
    }
    // Power-only pads may have no signal pins declaring a return rail. Preserve
    // that absence; the EMIR consumer resolves it through actual DEF net pairing.
    cell.get_power_supplies()[name] = {volts, candidates.size() == 1 ? *candidates.begin() : ""};
  }
}

namespace {

using PowerCondition = std::vector<std::pair<LogicOperationType, std::string>>;

PowerCondition powerCondition(LogicExpression& expression)
{
  PowerCondition condition;
  for (auto& term : expression.get_term_list()) {
    condition.emplace_back(term.get_operation_type(), term.get_port_name());
  }
  return condition;
}

auto internalPowerKey(TimingPowerArc& arc, TransType edge, const std::string& ground)
{
  return std::make_tuple(
      arc.get_source_port(),
      arc.get_sink_port(),
      arc.get_source_transition(),
      arc.get_sink_transition(),
      powerCondition(arc.get_when_expression()),
      edge,
      ground
  );
}

}  // namespace

void normalizeLibertyPowerTables(TimingCell& cell)
{
  const auto& supplies = cell.get_power_supplies();
  const auto& grounds = cell.get_ground_pins();
  if (supplies.empty() && grounds.empty()) {
    return;  // Preserve legacy libraries without declared PG pins.
  }
  const auto validate = [&](const std::string& rail) {
    if (!rail.empty() && !supplies.contains(rail) && !grounds.contains(rail)) {
      throw std::runtime_error("Unknown related_pg_pin '" + rail + "' in library " + cell.get_library_name());
    }
  };
  auto& arcs = cell.get_power_arc_list();
  using InternalKey = decltype(internalPowerKey(std::declval<TimingPowerArc&>(), TransType::kRise, ""));
  std::set<InternalKey> power_tables;
  for (auto& arc : arcs) {
    validate(arc.get_related_pg_port());
    const auto supply = supplies.find(arc.get_related_pg_port());
    if (supply == supplies.end() || supply->second.ground_pin.empty()) {
      continue;
    }
    for (const auto& [edge, table] : arc.get_energy_table_map()) {
      power_tables.insert(internalPowerKey(arc, edge, supply->second.ground_pin));
    }
  }
  // Ground-side characterization describes return current. Keep only the
  // paired power-side energy in total, clock-group and per-supply accounting.
  // Check each condition and edge before dropping a table: ground-only models
  // need a separate return-current model, not a silent zero or a VSS->VDD alias.
  std::erase_if(arcs, [&](TimingPowerArc& arc) {
    const auto& rail = arc.get_related_pg_port();
    if (!grounds.contains(rail)) {
      return false;
    }
    for (const auto& [edge, table] : arc.get_energy_table_map()) {
      const auto& values = table.get_value_list();
      const bool is_zero = std::all_of(values.begin(), values.end(), [](double value) { return value == 0.0; });
      if (!is_zero && !power_tables.contains(internalPowerKey(arc, edge, rail))) {
        throw std::runtime_error(
            "Ground internal_power for '" + rail + "' on signal '" + arc.get_sink_port()
            + "' has no matching power-side table in library " + cell.get_library_name()
        );
      }
    }
    return true;
  });

  auto& leakage = cell.get_leakage_power_list();
  std::set<std::pair<PowerCondition, std::string>> power_leakage;
  for (auto& table : leakage) {
    validate(table.get_related_pg_port());
    const auto supply = supplies.find(table.get_related_pg_port());
    if (supply != supplies.end() && !supply->second.ground_pin.empty()) {
      power_leakage.emplace(powerCondition(table.get_when_expression()), supply->second.ground_pin);
    }
  }
  std::erase_if(leakage, [&](TimingLeakagePower& table) {
    const auto& rail = table.get_related_pg_port();
    if (!grounds.contains(rail)) {
      return false;
    }
    if (table.get_leakage_power() != 0.0
        && !power_leakage.contains({powerCondition(table.get_when_expression()), rail})) {
      throw std::runtime_error(
          "Ground leakage_power for '" + rail + "' has no matching power-side table in library "
          + cell.get_library_name()
      );
    }
    return true;
  });
}

}  // namespace ipw
