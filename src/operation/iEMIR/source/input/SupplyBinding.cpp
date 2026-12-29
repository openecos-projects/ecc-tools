// SPDX-License-Identifier: MulanPSL-2.0
#include "SupplyBinding.hpp"

#include <algorithm>
#include <sstream>
#include <stdexcept>

namespace iemir {
namespace {

std::string netTypeName(NetType type)
{
  return type == NetType::kPower ? "POWER" : "GROUND";
}

std::string formatPinList(const std::vector<std::string>& pins)
{
  std::string joined;
  for (std::size_t i = 0; i < pins.size(); ++i) {
    if (i > 0) {
      joined += ", ";
    }
    joined += pins[i];
  }
  return joined;
}

std::string formatLineSuffix(std::size_t line_number)
{
  return line_number > 0 ? " (line " + std::to_string(line_number) + ")" : "";
}

}  // namespace

std::string PGConnectivityIndex::formatGroundCandidates(uint64_t instance_id) const
{
  const auto it = instance_ground_pins.find(instance_id);
  if (it == instance_ground_pins.end() || it->second.empty()) {
    return "<none>";
  }
  std::string joined;
  for (std::size_t i = 0; i < it->second.size(); ++i) {
    if (i > 0) {
      joined += ", ";
    }
    const auto& [pin_name, binding] = it->second[i];
    joined += pin_name + "->" + binding.net_name;
    if (!binding.connection.is_pg_use) {
      joined += " [non-pg]";
    } else if (!binding.connection.has_routing_metal) {
      joined += binding.connection.has_non_device_geometry ? " [non-metal]" : " [device-layer]";
    }
  }
  return joined;
}

void validateSupplyGroundNets(const std::map<std::string, std::string>& supply_ground_nets)
{
  for (const auto& [power_net, ground_net] : supply_ground_nets) {
    if (power_net.empty() || ground_net.empty() || power_net == ground_net) {
      throw std::invalid_argument("supply_ground_nets requires distinct, nonempty power/ground net names");
    }
  }
}

PGConnectivityIndex buildPGConnectivityIndex(const Design& design)
{
  PGConnectivityIndex index;
  for (const auto& net : design.nets) {
    auto [net_it, inserted] = index.net_types.emplace(net.name, net.type);
    if (!inserted && net_it->second != net.type) {
      throw std::runtime_error("[PG_CONNECTION_INVALID] Conflicting DEF net types for net " + net.name);
    }
    for (const auto& [key, conn] : net.pin_connections) {
      const PGPinBinding binding{net.name, net.type, conn};
      auto [entry, pin_inserted] = index.pin_connections.emplace(key, binding);
      if (!pin_inserted) {
        if (entry->second.net_name != net.name) {
          throw std::runtime_error("[PG_CONNECTION_INVALID] PG pin connected to more than one DEF net: "
                                   + design.formatInstance(key.instance_id) + "/" + key.pin_name + " (" + entry->second.net_name
                                   + " vs " + net.name + ")");
        }
        entry->second.connection.has_non_device_geometry = entry->second.connection.has_non_device_geometry || conn.has_non_device_geometry;
        entry->second.connection.has_routing_metal = entry->second.connection.has_routing_metal || conn.has_routing_metal;
        entry->second.connection.is_pg_use = entry->second.connection.is_pg_use && conn.is_pg_use;
        continue;
      }
      index.instance_net_pins[{key.instance_id, net.name}].emplace_back(key.pin_name, conn);
      if (net.type == NetType::kPower) {
        index.instance_power_pins[key.instance_id].emplace_back(key.pin_name, binding);
      } else {
        index.instance_ground_pins[key.instance_id].emplace_back(key.pin_name, binding);
      }
    }
  }

  for (auto& [key, pins] : index.instance_net_pins) {
    std::sort(pins.begin(), pins.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  }
  for (auto& [instance_id, pins] : index.instance_power_pins) {
    std::sort(pins.begin(), pins.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  }
  for (auto& [instance_id, pins] : index.instance_ground_pins) {
    std::sort(pins.begin(), pins.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  }
  return index;
}

void validateSupplyGroundNetsAgainstDesign(const std::map<std::string, std::string>& supply_ground_nets,
                                           const PGConnectivityIndex& connectivity)
{
  validateSupplyGroundNets(supply_ground_nets);
  for (const auto& [power_net, ground_net] : supply_ground_nets) {
    if (const auto it = connectivity.net_types.find(power_net); it != connectivity.net_types.end() && it->second != NetType::kPower) {
      throw std::invalid_argument("[PG_CONNECTION_INVALID] supply_ground_nets key '" + power_net
                                  + "' is a DEF GROUND net, expected POWER net");
    }
    if (const auto it = connectivity.net_types.find(ground_net); it != connectivity.net_types.end() && it->second != NetType::kGround) {
      throw std::invalid_argument("[PG_CONNECTION_INVALID] supply_ground_nets value '" + ground_net
                                  + "' is a DEF POWER net, expected GROUND net");
    }
  }
}

BoundSupplyReturn bindSupplyReturn(const Design& design, const PGConnectivityIndex& connectivity, uint64_t instance_id,
                                   const std::string& power_pin, const std::string& explicit_ground_pin, double voltage_v,
                                   double current_a, std::size_t line_number,
                                   const std::map<std::string, std::string>& supply_ground_nets)
{
  const PGPinBinding* power_binding = connectivity.findPin(PinKey{instance_id, power_pin});
  if (power_binding == nullptr || power_binding->net_type != NetType::kPower || !power_binding->connection.is_pg_use) {
    if (current_a != 0.0) {
      std::ostringstream msg;
      msg << "[PG_CONNECTION_INVALID] No matching DEF POWER PG connection for " << design.formatInstance(instance_id) << "/"
          << power_pin << formatLineSuffix(line_number);
      if (power_binding != nullptr) {
        msg << " (connected to " << netTypeName(power_binding->net_type) << " net '" << power_binding->net_name << "'"
            << (power_binding->connection.is_pg_use ? "" : ", non-PG pin USE") << ")";
      }
      throw std::runtime_error(msg.str());
    }
    return {explicit_ground_pin, "", ""};
  }

  const std::string& power_net = power_binding->net_name;

  // Case 1: Liberty explicitly provided the return ground pin; validate against DEF.
  if (!explicit_ground_pin.empty()) {
    const PGPinBinding* ground_binding = connectivity.findPin(PinKey{instance_id, explicit_ground_pin});
    if (ground_binding == nullptr || ground_binding->net_type != NetType::kGround || !ground_binding->connection.is_pg_use) {
      if (current_a != 0.0) {
        std::ostringstream msg;
        msg << "[PG_CONNECTION_INVALID] No matching DEF GROUND PG connection for " << design.formatInstance(instance_id) << "/"
            << explicit_ground_pin << formatLineSuffix(line_number);
        if (ground_binding != nullptr) {
          msg << " (connected to " << netTypeName(ground_binding->net_type) << " net '" << ground_binding->net_name << "'"
              << (ground_binding->connection.is_pg_use ? "" : ", non-PG pin USE") << ")";
        }
        throw std::runtime_error(msg.str());
      }
      return {explicit_ground_pin, power_net, ""};
    }
    return {explicit_ground_pin, power_net, ground_binding->net_name};
  }

  // Case 2: Liberty left ground_pin unspecified; resolve through actual DEF net pairing.
  const auto mapped = supply_ground_nets.find(power_net);
  if (mapped == supply_ground_nets.end()) {
    if (current_a == 0.0) {
      return {"", power_net, ""};
    }
    std::ostringstream msg;
    msg << "[SUPPLY_PAIR_MISSING] Missing return ground net for " << design.formatInstance(instance_id) << "/" << power_pin
        << " on DEF POWER net '" << power_net << "'" << formatLineSuffix(line_number) << " (voltage=" << voltage_v
        << " V, power=" << (voltage_v * current_a) << " W; instance DEF ground pins: "
        << connectivity.formatGroundCandidates(instance_id) << "). Configure supply_ground_nets with '" << power_net
        << "': '<ground_net>'.";
    throw std::runtime_error(msg.str());
  }

  const std::string& target_ground_net = mapped->second;
  const auto net_type_it = connectivity.net_types.find(target_ground_net);
  if (net_type_it == connectivity.net_types.end() || net_type_it->second != NetType::kGround) {
    if (current_a == 0.0) {
      return {"", power_net, ""};
    }
    std::ostringstream msg;
    msg << "[RETURN_NOT_CONNECTED] Configured return ground net '" << target_ground_net << "' for POWER net '" << power_net
        << "' is not a DEF GROUND net (required by " << design.formatInstance(instance_id) << "/" << power_pin
        << formatLineSuffix(line_number) << "; instance DEF ground pins: " << connectivity.formatGroundCandidates(instance_id)
        << ")";
    throw std::runtime_error(msg.str());
  }

  const auto pins_it = connectivity.instance_net_pins.find({instance_id, target_ground_net});
  if (pins_it == connectivity.instance_net_pins.end() || pins_it->second.empty()) {
    if (current_a == 0.0) {
      return {"", power_net, ""};
    }
    std::ostringstream msg;
    msg << "[RETURN_NOT_CONNECTED] Instance " << design.formatInstance(instance_id) << " has no PG pin connected to configured "
        << "return GROUND net '" << target_ground_net << "' for " << power_pin << " (net '" << power_net << "')"
        << formatLineSuffix(line_number) << "; instance DEF ground pins: " << connectivity.formatGroundCandidates(instance_id);
    throw std::runtime_error(msg.str());
  }

  // Only physical routing-metal PG ground pins (USE GROUND with routing-layer rectangles)
  // are valid return-current terminals. Exclude device-layer well pins (e.g. VPW),
  // cut-only pins, and tied-low SIGNAL pins so return current is never routed into them.
  std::vector<std::string> return_pins;
  for (const auto& [pin_name, conn] : pins_it->second) {
    if (conn.is_pg_use && conn.has_routing_metal) {
      return_pins.push_back(pin_name);
    }
  }

  if (return_pins.size() == 1) {
    return {return_pins.front(), power_net, target_ground_net};
  }
  if (current_a == 0.0) {
    return {"", power_net, ""};
  }
  if (return_pins.size() > 1) {
    std::ostringstream msg;
    msg << "[RETURN_AMBIGUOUS] Instance " << design.formatInstance(instance_id)
        << " has multiple routing-metal PG ground pins connected to return GROUND net '" << target_ground_net << "' for "
        << power_pin << " (net '" << power_net << "')" << formatLineSuffix(line_number) << ": " << formatPinList(return_pins);
    throw std::runtime_error(msg.str());
  }
  std::ostringstream msg;
  msg << "[RETURN_NOT_CONNECTED] Instance " << design.formatInstance(instance_id)
      << " has no routing-metal PG ground pin connected to configured return GROUND net '" << target_ground_net << "' for "
      << power_pin << " (net '" << power_net << "')" << formatLineSuffix(line_number)
      << "; instance DEF ground pins: " << connectivity.formatGroundCandidates(instance_id);
  throw std::runtime_error(msg.str());
}

}  // namespace iemir
