// SPDX-License-Identifier: MulanPSL-2.0
#include "SupplyPower.hpp"

#include <stdexcept>

namespace ipw {

std::string resolvePowerSupply(TimingCell& cell, const std::string& pg_pin, const std::string& signal_pin)
{
  const auto& supplies = cell.get_power_supplies();
  if (supplies.empty()) {
    return "";
  }
  if (supplies.contains(pg_pin)) {
    return pg_pin;
  }
  const auto& ports = cell.get_port_map();
  const auto port = ports.find(signal_pin);
  const std::string related = port == ports.end() ? "" : port->second.get_related_power_pin();
  if (pg_pin.empty() && related.empty() && supplies.size() == 1) {
    return supplies.begin()->first;
  }
  // Liberty internal_power and leakage_power may name the return pin.
  // Account for the energy on the paired supply, including shared grounds
  // where the signal's related_power_pin identifies the correct domain.
  if (const auto supply = supplies.find(related); supply != supplies.end()
      && (pg_pin.empty() || supply->second.ground_pin == pg_pin)) {
    return supply->first;
  }
  if (!pg_pin.empty() && related.empty()) {
    const std::string* match = nullptr;
    for (const auto& [name, supply] : supplies) {
      if (supply.ground_pin != pg_pin) {
        continue;
      }
      if (match != nullptr) {
        throw std::runtime_error("Ambiguous return pin '" + pg_pin + "' in library " + cell.get_library_name());
      }
      match = &name;
    }
    if (match != nullptr) {
      return *match;
    }
  }
  throw std::runtime_error(
      "Missing or invalid power supply '" + (pg_pin.empty() ? related : pg_pin) + "' for signal '" + signal_pin
      + "' in library " + cell.get_library_name()
  );
}

double supplyVoltage(TimingCell& cell, const std::string& pg_pin)
{
  return pg_pin.empty() ? cell.get_nom_voltage() : cell.get_power_supplies().at(pg_pin).voltage;
}

}  // namespace ipw
