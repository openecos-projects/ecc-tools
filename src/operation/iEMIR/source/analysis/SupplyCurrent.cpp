// SPDX-License-Identifier: MulanPSL-2.0
#include "Analysis.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace iemir {
namespace {

constexpr double kVoltageTolerance = 1.e-6;

// NetGrid contact vectors are deduplicated during grid construction.
void distributeUniform(std::vector<double>& node_currents, const std::vector<std::size_t>& nodes, double current)
{
  if (nodes.empty()) {
    return;
  }
  const double share = current / static_cast<double>(nodes.size());
  for (std::size_t node_id : nodes) {
    node_currents[node_id] += share;
  }
}

int32_t countInstanceGraphs(const PowerGrid& grid, uint64_t instance_id, NetType type, const SupplyLookup* lookup)
{
  if (lookup != nullptr) {
    const auto& table = type == NetType::kPower ? lookup->power_graph_counts : lookup->ground_graph_counts;
    const auto it = table.find(instance_id);
    return it == table.end() ? 0 : it->second;
  }
  int32_t count = 0;
  for (const auto& net : grid.nets) {
    if (net.net_type == type && net.instance_nodes.contains(instance_id)) {
      ++count;
    }
  }
  return count;
}

}  // namespace

SupplyLookup buildSupplyLookup(const Design& design, const PowerGrid& grid)
{
  SupplyLookup lookup;
  lookup.connectivity = buildPGConnectivityIndex(design);
  for (const auto& net : grid.nets) {
    auto& counts = net.net_type == NetType::kPower ? lookup.power_graph_counts : lookup.ground_graph_counts;
    for (const auto& [instance_id, nodes] : net.instance_nodes) {
      ++counts[instance_id];
    }
  }
  return lookup;
}

double resolveNetSourceVoltage(const NetGrid& net_grid, const FrameLoads& loads)
{
  if (net_grid.net_type == NetType::kGround) {
    return 0.0;
  }
  bool has_voltage = false;
  double min_voltage = std::numeric_limits<double>::max();
  double max_voltage = 0.0;
  auto addVoltage = [&](double value, uint64_t instance_id, const std::string& pin) {
    if (!std::isfinite(value) || value <= 0.0) {
      return;
    }
    const double next_min = has_voltage ? std::min(min_voltage, value) : value;
    const double next_max = has_voltage ? std::max(max_voltage, value) : value;
    if (next_max - next_min > kVoltageTolerance) {
      throw std::runtime_error("Inconsistent source voltages on net " + net_grid.net_name + ": " + std::to_string(next_min)
                               + " V versus " + std::to_string(next_max) + " V at instance " + std::to_string(instance_id) + "/"
                               + pin);
    }
    min_voltage = next_min;
    max_voltage = next_max;
    has_voltage = true;
  };

  if (const auto logical_it = loads.net_source_voltages_v.find(net_grid.net_name);
      logical_it != loads.net_source_voltages_v.end() && std::isfinite(logical_it->second) && logical_it->second > 0.0) {
    min_voltage = logical_it->second;
    max_voltage = logical_it->second;
    has_voltage = true;
  }

  for (const auto& [instance_id, nodes] : net_grid.instance_nodes) {
    const auto found = loads.instances.find(instance_id);
    if (found == loads.instances.end()) {
      continue;
    }
    if (const auto* generic = std::get_if<GenericLoad>(&found->second)) {
      if (generic->power_net.empty() ? (generic->current_a > 0.0 || !has_voltage) : (generic->power_net == net_grid.net_name)) {
        addVoltage(generic->voltage_v, instance_id, "<single-supply>");
      }
    } else if (const auto* supplies = std::get_if<std::vector<SupplyLoad>>(&found->second)) {
      for (const auto& supply : *supplies) {
        const auto contact = net_grid.instance_pin_nodes.find(PinKey{instance_id, supply.power_pin});
        if (contact != net_grid.instance_pin_nodes.end() && !contact->second.empty()) {
          addVoltage(supply.voltage_v, instance_id, supply.power_pin);
        }
      }
    }
  }

  if (!has_voltage) {
    throw std::runtime_error("Power graph source voltage is unavailable on net " + net_grid.net_name);
  }
  return 0.5 * (min_voltage + max_voltage);
}

void buildNetCurrentVector(const PowerGrid& grid, const NetGrid& net_grid, const FrameLoads& loads,
                           std::vector<double>& node_currents, double& pin_mapped_current_a, double& generic_current_a,
                           const SupplyLookup* lookup)
{
  node_currents.assign(net_grid.nodes.size(), 0.0);
  pin_mapped_current_a = 0.0;
  generic_current_a = 0.0;

  const bool is_ground = net_grid.net_type == NetType::kGround;
  const double sign = is_ground ? 1.0 : -1.0;

  for (const auto& [instance_id, nodes] : net_grid.instance_nodes) {
    const auto found = loads.instances.find(instance_id);
    if (found == loads.instances.end()) {
      continue;
    }
    if (const auto* supplies = std::get_if<std::vector<SupplyLoad>>(&found->second)) {
      for (const auto& supply : *supplies) {
        const PinKey key{instance_id, is_ground ? supply.ground_pin : supply.power_pin};
        const auto contact = net_grid.instance_pin_nodes.find(key);
        if (contact == net_grid.instance_pin_nodes.end() || contact->second.empty()) {
          continue;
        }
        distributeUniform(node_currents, contact->second, sign * supply.current_a);
        pin_mapped_current_a += supply.current_a;
      }
    } else if (const auto* generic = std::get_if<GenericLoad>(&found->second)) {
      if (generic->current_a == 0.0 || nodes.empty()) {
        continue;
      }
      const int32_t graph_count = countInstanceGraphs(grid, instance_id, net_grid.net_type, lookup);
      if (graph_count <= 0) {
        throw std::runtime_error("Invalid instance power graph mapping for instance " + std::to_string(instance_id));
      }
      const double rail_current = generic->current_a / static_cast<double>(graph_count);
      generic_current_a += rail_current;
      distributeUniform(node_currents, nodes, sign * rail_current);
    }
  }
}

SupplyCoverage computeSupplyCoverage(const Design& design, const PowerGrid& grid, const FrameLoads& loads,
                                     bool allow_unmapped_pg_pins, const SupplyLookup* lookup)
{
  SupplyLookup local_lookup;
  const SupplyLookup& resolved = lookup != nullptr ? *lookup : (local_lookup = buildSupplyLookup(design, grid));
  const auto& connectivity = resolved.connectivity;

  struct MissingNetSummary
  {
    NetType type = NetType::kPower;
    std::size_t load_count = 0;
    double power_w = 0.0;
    std::string example;
  };
  std::map<std::string, MissingNetSummary> missing_nets;
  std::string first_missing_contact_error;

  SupplyCoverage coverage;
  coverage.allow_unmapped_pg_pins = allow_unmapped_pg_pins;

  bool design_has_power_nets = false;
  bool design_has_ground_nets = false;
  for (const auto& [unused_name, type] : connectivity.net_types) {
    design_has_power_nets = design_has_power_nets || type == NetType::kPower;
    design_has_ground_nets = design_has_ground_nets || type == NetType::kGround;
  }

  for (const auto& [instance_id, load] : loads.instances) {
    if (const auto* generic = std::get_if<GenericLoad>(&load)) {
      if (generic->current_a != 0.0 && !allow_unmapped_pg_pins) {
        const double power_w = generic->voltage_v * generic->current_a;
        auto checkGenericSide = [&](NetType side_type, bool design_has_side) {
          if (!design_has_side) {
            return;
          }
          const auto& table = side_type == NetType::kPower ? connectivity.instance_power_pins : connectivity.instance_ground_pins;
          const auto it = table.find(instance_id);
          std::set<std::string> connected_nets;
          if (it != table.end()) {
            for (const auto& [pin_name, binding] : it->second) {
              if (binding.connection.is_pg_use) {
                connected_nets.insert(binding.net_name);
              }
            }
          }
          if (connected_nets.empty()) {
            throw std::runtime_error("[PG_CONNECTION_INVALID] No matching DEF "
                                     + std::string(side_type == NetType::kPower ? "POWER" : "GROUND")
                                     + " PG connection for single-supply " + design.formatInstance(instance_id));
          }
          bool has_any_contact = false;
          for (const auto& net_name : connected_nets) {
            const NetGrid* net_grid = grid.findNet(net_name);
            if (net_grid == nullptr) {
              auto& entry = missing_nets[net_name];
              if (entry.load_count == 0) {
                entry.type = side_type;
                entry.example = design.formatInstance(instance_id) + "/<single-supply>";
              }
              ++entry.load_count;
              entry.power_w += power_w;
              continue;
            }
            const auto node_it = net_grid->instance_nodes.find(instance_id);
            if (node_it != net_grid->instance_nodes.end() && !node_it->second.empty()) {
              has_any_contact = true;
            }
          }
          if (!has_any_contact && first_missing_contact_error.empty()) {
            first_missing_contact_error = "[NO_CONTACT] Single-supply instance has no "
                                          + std::string(side_type == NetType::kPower ? "POWER" : "GROUND")
                                          + " graph contact: " + design.formatInstance(instance_id)
                                          + " net=" + *connected_nets.begin();
          }
        };
        checkGenericSide(NetType::kPower, design_has_power_nets);
        checkGenericSide(NetType::kGround, design_has_ground_nets);
      }
      continue;
    }
    const auto* supplies = std::get_if<std::vector<SupplyLoad>>(&load);
    if (supplies == nullptr) {
      continue;
    }
    std::string instance_name;
    if (auto name_it = design.instance_id_to_name.find(instance_id); name_it != design.instance_id_to_name.end()) {
      instance_name = name_it->second;
    }

    for (const auto& supply : *supplies) {
      const double power_w = supply.voltage_v * supply.current_a;
      auto checkContact = [&](const std::string& pin_name, NetType expected_type) -> std::pair<std::string, bool> {
        if (pin_name.empty()) {
          if (supply.current_a != 0.0) {
            throw std::runtime_error("[SUPPLY_PAIR_MISSING] Missing " + std::string(expected_type == NetType::kPower ? "power" : "return ground")
                                     + " pin for " + design.formatInstance(instance_id) + "/" + supply.power_pin
                                     + ". Configure supply_ground_nets.");
          }
          return {"", false};
        }
        const PGPinBinding* binding = connectivity.findPin(PinKey{instance_id, pin_name});
        if (binding == nullptr || binding->net_type != expected_type || !binding->connection.is_pg_use) {
          if (supply.current_a != 0.0) {
            throw std::runtime_error("[PG_CONNECTION_INVALID] No matching DEF "
                                     + std::string(expected_type == NetType::kPower ? "POWER" : "GROUND") + " PG connection for "
                                     + design.formatInstance(instance_id) + "/" + pin_name);
          }
          return {"", false};
        }
        const NetGrid* net_grid = grid.findNet(binding->net_name);
        if (net_grid == nullptr) {
          if (supply.current_a != 0.0 && !allow_unmapped_pg_pins) {
            auto& entry = missing_nets[binding->net_name];
            if (entry.load_count == 0) {
              entry.type = expected_type;
              entry.example = design.formatInstance(instance_id) + "/" + pin_name;
            }
            ++entry.load_count;
            entry.power_w += power_w;
          }
          return {binding->net_name, false};
        }
        const auto contact = net_grid->instance_pin_nodes.find(PinKey{instance_id, pin_name});
        const bool active = contact != net_grid->instance_pin_nodes.end() && !contact->second.empty();
        if (!active && supply.current_a != 0.0 && !allow_unmapped_pg_pins && first_missing_contact_error.empty()) {
          first_missing_contact_error = "[NO_CONTACT] PG pin has no graph contact: " + design.formatInstance(instance_id)
                                        + " pin=" + pin_name + " net=" + binding->net_name;
        }
        return {binding->net_name, active};
      };

      const auto [power_net, power_active] = checkContact(supply.power_pin, NetType::kPower);
      const auto [ground_net, ground_active] = checkContact(supply.ground_pin, NetType::kGround);
      coverage.total_explicit_supply_power_w += power_w;
      if (power_active) {
        coverage.power_side_analyzed_w += power_w;
      } else {
        coverage.unmapped_power_current_a += supply.current_a;
      }
      if (!ground_active) {
        coverage.unmapped_ground_current_a += supply.current_a;
      }
      if (!power_active || !ground_active) {
        ++coverage.supplies_without_both_contacts;
        coverage.incomplete_supply_power_w += power_w;
        coverage.gaps.push_back(SupplyGap{
            loads.window.index,
            instance_id,
            instance_name,
            supply.power_pin,
            supply.ground_pin,
            supply.voltage_v,
            supply.current_a,
            power_net,
            ground_net,
            power_active,
            ground_active,
        });
      }
    }
  }

  if (!missing_nets.empty()) {
    std::ostringstream msg;
    msg << "[SOURCE_MISSING] Required power/ground net(s) have no PLOC sources or constructed grid:";
    for (const auto& [net_name, stats] : missing_nets) {
      msg << " " << net_name << " (" << (stats.type == NetType::kPower ? "POWER" : "GROUND") << ", " << stats.load_count
          << " active loads, " << stats.power_w << " W, e.g. " << stats.example << ");";
    }
    msg << " Provide PLOC sources for all active supply/ground nets or set allow_unmapped_pg_pins=true for exploratory analysis.";
    throw std::runtime_error(msg.str());
  }
  if (!first_missing_contact_error.empty()) {
    throw std::runtime_error(first_missing_contact_error);
  }

  return coverage;
}

}  // namespace iemir
