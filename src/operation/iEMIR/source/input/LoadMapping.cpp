// SPDX-License-Identifier: MulanPSL-2.0
#include "LoadMapping.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace iemir {
namespace {

constexpr double kLogicalVoltageTolerance = 1.e-6;
constexpr std::size_t kMaxDiagnosticSamples = 5;

void recordLogicalNetVoltage(std::map<std::string, std::pair<double, double>>& net_voltages, const std::string& net_name,
                             double voltage_v, const Design& design, uint64_t instance_id, const std::string& pin_name)
{
  if (net_name.empty() || !std::isfinite(voltage_v) || voltage_v <= 0.0) {
    return;
  }
  auto [it, inserted] = net_voltages.emplace(net_name, std::make_pair(voltage_v, voltage_v));
  if (inserted) {
    return;
  }
  const double next_min = std::min(it->second.first, voltage_v);
  const double next_max = std::max(it->second.second, voltage_v);
  if (next_max - next_min > kLogicalVoltageTolerance) {
    throw std::runtime_error("[VOLTAGE_CONFLICT] Inconsistent source voltages on DEF POWER net '" + net_name + "': "
                             + std::to_string(next_min) + " V versus " + std::to_string(next_max) + " V at "
                             + design.formatInstance(instance_id) + "/" + pin_name);
  }
  it->second = {next_min, next_max};
}

}  // namespace

void SupplyConsistencyTracker::verify(const InstancePowerWindow& window, const FrameLoads& loads, const Design& design)
{
  if (window.mode != ecc::PowerMode::kWindowed) {
    return;
  }
  const bool first = _baseline.empty();
  decltype(_baseline) current;
  for (const auto& [instance_id, load] : loads.instances) {
    if (const auto* generic = std::get_if<GenericLoad>(&load)) {
      auto key = std::make_pair(instance_id, std::string{});
      const SupplySignature sig{"", "", "", generic->voltage_v};
      if (first) {
        current.emplace(std::move(key), sig);
      } else {
        const auto found = _baseline.find(key);
        if (found == _baseline.end() || found->second != sig) {
          throw std::runtime_error("Window supply changed for " + design.formatInstance(instance_id));
        }
        current.emplace(std::move(key), sig);
      }
      continue;
    }
    const auto& supplies = std::get<std::vector<SupplyLoad>>(load);
    for (const auto& supply : supplies) {
      auto key = std::make_pair(instance_id, supply.power_pin);
      const SupplySignature sig{supply.ground_pin, supply.power_net, supply.ground_net, supply.voltage_v};
      if (first) {
        current.emplace(std::move(key), sig);
      } else {
        const auto found = _baseline.find(key);
        if (found == _baseline.end() || found->second != sig) {
          throw std::runtime_error("Window supply changed for " + design.formatInstance(instance_id) + "/" + supply.power_pin);
        }
        current.emplace(std::move(key), sig);
      }
    }
  }
  if (first) {
    if (!current.empty()) {
      _baseline.swap(current);
    }
    return;
  }
  if (current.size() != _baseline.size()) {
    for (const auto& [key, unused] : _baseline) {
      if (!current.contains(key)) {
        throw std::runtime_error("Window supply changed: missing baseline " + design.formatInstance(key.first)
                                 + (key.second.empty() ? "" : "/" + key.second));
      }
    }
  }
}

FrameLoads mapPowerRecords(const Design& design, const PGConnectivityIndex& connectivity,
                           const InstancePowerWindow& window, const std::vector<InstancePowerRecord>& records,
                           const std::filesystem::path& power_path,
                           const std::map<std::string, std::string>& supply_ground_nets,
                           SupplyConsistencyTracker* tracker)
{
  try {
    validateSupplyGroundNetsAgainstDesign(supply_ground_nets, connectivity);

    FrameLoads result;
    result.window = window;
    std::map<uint64_t, double> total_current_by_instance;
    std::map<std::string, std::pair<double, double>> logical_net_voltages;
    std::vector<std::string> unknown_positive_samples;

    for (const auto& record : records) {
      const double record_power = record.totalPower();
      result.report_total_power_w += record_power;

      auto found = design.instance_name_to_id.find(record.instance_name);
      if (found == design.instance_name_to_id.end() && !record.instance_name.empty() && record.instance_name.front() == '\\') {
        found = design.instance_name_to_id.find(record.instance_name.substr(1));
      }
      if (found == design.instance_name_to_id.end()) {
        ++result.unknown_records;
        if (record_power > 0.0) {
          ++result.unknown_positive_records;
          result.unknown_positive_power_w += record_power;
          if (unknown_positive_samples.size() < kMaxDiagnosticSamples) {
            unknown_positive_samples.push_back(record.instance_name);
          }
        }
        continue;
      }

      const uint64_t instance_id = found->second;
      const double current = record.averageCurrent();
      auto existing = result.instances.find(instance_id);
      if (record.power_pin.empty()) {
        if (existing != result.instances.end()) {
          throw std::runtime_error("Duplicate power records resolve to DEF instance " + design.formatInstance(instance_id));
        }
        std::set<std::string> seen_nets;
        if (const auto p_it = connectivity.instance_power_pins.find(instance_id); p_it != connectivity.instance_power_pins.end()) {
          for (const auto& [pin_name, binding] : p_it->second) {
            if (binding.connection.is_pg_use) {
              seen_nets.insert(binding.net_name);
            }
          }
        }
        std::string single_power_net;
        if (seen_nets.size() == 1) {
          single_power_net = *seen_nets.begin();
          recordLogicalNetVoltage(logical_net_voltages, single_power_net, record.voltage, design, instance_id, "<single-supply>");
        }
        result.instances.emplace(instance_id, GenericLoad{record.voltage, current, std::move(single_power_net)});
      } else {
        if (existing == result.instances.end()) {
          existing = result.instances.emplace(instance_id, std::vector<SupplyLoad>{}).first;
        } else if (std::holds_alternative<GenericLoad>(existing->second)) {
          throw std::runtime_error("Duplicate power records resolve to DEF instance " + design.formatInstance(instance_id));
        }
        auto& supplies = std::get<std::vector<SupplyLoad>>(existing->second);
        for (const auto& entry : supplies) {
          if (entry.power_pin == record.power_pin) {
            throw std::runtime_error("Duplicate supply power for DEF instance " + design.formatInstance(instance_id) + "/"
                                     + record.power_pin);
          }
        }
        const BoundSupplyReturn bound = bindSupplyReturn(design, connectivity, instance_id, record.power_pin, record.ground_pin,
                                                         record.voltage, current, record.line_number, supply_ground_nets);
        if (!bound.power_net.empty()) {
          recordLogicalNetVoltage(logical_net_voltages, bound.power_net, record.voltage, design, instance_id, record.power_pin);
        }
        supplies.push_back(
            SupplyLoad{record.power_pin, bound.ground_pin, record.voltage, current, bound.power_net, bound.ground_net});
      }

      double& total_current = total_current_by_instance[instance_id];
      total_current += current;
      if (!std::isfinite(total_current)) {
        throw std::runtime_error("Non-finite total current for DEF instance " + design.formatInstance(instance_id));
      }
      result.matched_total_power_w += record_power;
    }

    for (const auto& [net_name, bounds] : logical_net_voltages) {
      result.net_source_voltages_v[net_name] = 0.5 * (bounds.first + bounds.second);
    }

    if (!std::isfinite(result.report_total_power_w)) {
      throw std::runtime_error("Non-finite total power in dataset");
    }
    if (result.unknown_positive_records > 0) {
      std::ostringstream msg;
      msg << "[UNMATCHED_INSTANCE] " << result.unknown_positive_records << " positive power record(s) totaling "
          << result.unknown_positive_power_w << " W did not match any DEF instance (examples: ";
      for (std::size_t i = 0; i < unknown_positive_samples.size(); ++i) {
        if (i > 0) {
          msg << ", ";
        }
        msg << unknown_positive_samples[i];
      }
      msg << ")";
      throw std::runtime_error(msg.str());
    }
    // A quiet interval is a valid zero RHS and still needs a solve.
    if (result.instances.empty() || (result.matched_total_power_w <= 0.0 && result.report_total_power_w > 0.0)) {
      throw std::runtime_error("No non-zero Instance power matched the DEF design.");
    }
    if (tracker != nullptr) {
      tracker->verify(window, result, design);
    }
    return result;
  } catch (const std::exception& error) {
    throw std::runtime_error("Power window " + std::to_string(window.index) + " (" + power_path.string() + "): " + error.what());
  }
}

}  // namespace iemir
