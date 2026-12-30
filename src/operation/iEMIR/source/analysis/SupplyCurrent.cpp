// SPDX-License-Identifier: MulanPSL-2.0
#include "Analysis.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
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
  for (const auto& net : design.nets) {
    for (const auto& [key, has_geometry] : net.pin_has_geometry) {
      auto [entry, inserted] = lookup.pin_connections.emplace(key, std::make_pair(net.name, net.type));
      if (!inserted && entry->second.first != net.name) {
        throw std::runtime_error("PG pin connected to more than one net: instance " + std::to_string(key.instance_id) + "/"
                                 + key.pin_name);
      }
    }
  }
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

  for (const auto& [instance_id, nodes] : net_grid.instance_nodes) {
    const auto found = loads.instances.find(instance_id);
    if (found == loads.instances.end()) {
      continue;
    }
    if (const auto* generic = std::get_if<GenericLoad>(&found->second)) {
      addVoltage(generic->voltage_v, instance_id, "<single-supply>");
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
  const auto& connections = resolved.pin_connections;

  SupplyCoverage coverage;
  coverage.allow_unmapped_pg_pins = allow_unmapped_pg_pins;

  for (const auto& [instance_id, load] : loads.instances) {
    const auto* supplies = std::get_if<std::vector<SupplyLoad>>(&load);
    if (supplies == nullptr) {
      continue;
    }
    std::string instance_name;
    if (auto name_it = design.instance_id_to_name.find(instance_id); name_it != design.instance_id_to_name.end()) {
      instance_name = name_it->second;
    }

    for (const auto& supply : *supplies) {
      auto checkContact = [&](const std::string& pin_name, NetType expected_type) -> std::pair<std::string, bool> {
        const auto found = connections.find(PinKey{instance_id, pin_name});
        if (found == connections.end() || found->second.second != expected_type) {
          if (supply.current_a != 0.0) {
            throw std::runtime_error("No matching DEF PG connection for instance " + std::to_string(instance_id) + "/" + pin_name);
          }
          return {"", false};
        }
        const NetGrid* net_grid = grid.findNet(found->second.first);
        bool active = false;
        if (net_grid != nullptr) {
          const auto contact = net_grid->instance_pin_nodes.find(PinKey{instance_id, pin_name});
          active = contact != net_grid->instance_pin_nodes.end() && !contact->second.empty();
          if (!active && supply.current_a != 0.0 && !allow_unmapped_pg_pins) {
            throw std::runtime_error("PG pin has no graph contact: instance " + std::to_string(instance_id) + "/" + pin_name);
          }
        }
        return {found->second.first, active};
      };

      const auto [power_net, power_active] = checkContact(supply.power_pin, NetType::kPower);
      const auto [ground_net, ground_active] = checkContact(supply.ground_pin, NetType::kGround);
      const double power_w = supply.voltage_v * supply.current_a;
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

  return coverage;
}

}  // namespace iemir
