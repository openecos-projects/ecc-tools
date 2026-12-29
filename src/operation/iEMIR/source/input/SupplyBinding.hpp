// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Design.hpp"

namespace iemir {

struct PGPinBinding
{
  std::string net_name;
  NetType net_type = NetType::kPower;
  PGPinConnection connection;
};

struct PGConnectivityIndex
{
  std::map<PinKey, PGPinBinding> pin_connections;
  // (instance_id, net_name) -> sorted list of (pin_name, PGPinConnection).
  std::map<std::pair<uint64_t, std::string>, std::vector<std::pair<std::string, PGPinConnection>>> instance_net_pins;
  // instance_id -> sorted list of (pin_name, PGPinBinding) for POWER and GROUND nets.
  std::unordered_map<uint64_t, std::vector<std::pair<std::string, PGPinBinding>>> instance_power_pins;
  std::unordered_map<uint64_t, std::vector<std::pair<std::string, PGPinBinding>>> instance_ground_pins;
  std::map<std::string, NetType> net_types;

  const PGPinBinding* findPin(const PinKey& key) const
  {
    const auto it = pin_connections.find(key);
    return it == pin_connections.end() ? nullptr : &it->second;
  }

  std::string formatGroundCandidates(uint64_t instance_id) const;
};

struct BoundSupplyReturn
{
  std::string ground_pin;
  std::string power_net;
  std::string ground_net;
};

void validateSupplyGroundNets(const std::map<std::string, std::string>& supply_ground_nets);

PGConnectivityIndex buildPGConnectivityIndex(const Design& design);

void validateSupplyGroundNetsAgainstDesign(const std::map<std::string, std::string>& supply_ground_nets,
                                           const PGConnectivityIndex& connectivity);

// Resolve logical power/ground net and return pin for one per-supply power record.
// Liberty's explicit ground_pin is authoritative and validated against DEF.
// When explicit_ground_pin is empty, supply_ground_nets maps the DEF power net to
// the target DEF ground net and selects the unique routing-metal PG ground pin on the instance.
BoundSupplyReturn bindSupplyReturn(const Design& design, const PGConnectivityIndex& connectivity, uint64_t instance_id,
                                   const std::string& power_pin, const std::string& explicit_ground_pin, double voltage_v,
                                   double current_a, std::size_t line_number,
                                   const std::map<std::string, std::string>& supply_ground_nets);

}  // namespace iemir
