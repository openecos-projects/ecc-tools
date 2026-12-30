// SPDX-License-Identifier: MulanPSL-2.0
#include "LoadMapping.hpp"

#include <cmath>
#include <stdexcept>

namespace iemir {

void SupplyConsistencyTracker::verify(const InstancePowerWindow& window, const std::vector<InstancePowerRecord>& records)
{
  if (window.mode != ecc::PowerMode::kWindowed) {
    return;
  }
  const bool first = _baseline.empty();
  decltype(_baseline) initial;
  for (const auto& record : records) {
    auto key = std::make_pair(record.instance_name, record.power_pin);
    auto supply = std::make_pair(record.ground_pin, record.voltage);
    if (first) {
      initial.emplace(std::move(key), std::move(supply));
    } else {
      const auto found = _baseline.find(key);
      if (found == _baseline.end() || found->second != supply) {
        throw std::runtime_error("Window supply changed for " + record.instance_name + "/" + record.power_pin);
      }
    }
  }
  if (first && !initial.empty()) {
    _baseline.swap(initial);
  }
}

FrameLoads mapPowerRecords(const Design& design, const InstancePowerWindow& window,
                           const std::vector<InstancePowerRecord>& records, const std::filesystem::path& power_path,
                           SupplyConsistencyTracker* tracker)
{
  try {
    if (tracker != nullptr) {
      tracker->verify(window, records);
    }

    FrameLoads result;
    result.window = window;
    std::map<uint64_t, double> total_current_by_instance;

    for (const auto& record : records) {
      const double record_power = record.totalPower();
      result.report_total_power_w += record_power;

      auto found = design.instance_name_to_id.find(record.instance_name);
      if (found == design.instance_name_to_id.end() && !record.instance_name.empty() && record.instance_name.front() == '\\') {
        found = design.instance_name_to_id.find(record.instance_name.substr(1));
      }
      if (found == design.instance_name_to_id.end()) {
        ++result.unknown_records;
        continue;
      }

      const uint64_t instance_id = found->second;
      const double current = record.averageCurrent();
      auto existing = result.instances.find(instance_id);
      if (record.power_pin.empty()) {
        if (existing != result.instances.end()) {
          throw std::runtime_error("Duplicate power records resolve to DEF instance " + record.instance_name);
        }
        result.instances.emplace(instance_id, GenericLoad{record.voltage, current});
      } else {
        if (existing == result.instances.end()) {
          existing = result.instances.emplace(instance_id, std::vector<SupplyLoad>{}).first;
        } else if (std::holds_alternative<GenericLoad>(existing->second)) {
          throw std::runtime_error("Duplicate power records resolve to DEF instance " + record.instance_name);
        }
        auto& supplies = std::get<std::vector<SupplyLoad>>(existing->second);
        for (const auto& entry : supplies) {
          if (entry.power_pin == record.power_pin) {
            throw std::runtime_error("Duplicate supply power for DEF instance " + record.instance_name + "/" + record.power_pin);
          }
        }
        supplies.push_back(SupplyLoad{record.power_pin, record.ground_pin, record.voltage, current});
      }

      double& total_current = total_current_by_instance[instance_id];
      total_current += current;
      if (!std::isfinite(total_current)) {
        throw std::runtime_error("Non-finite total current for DEF instance " + record.instance_name);
      }
      result.matched_total_power_w += record_power;
    }

    if (!std::isfinite(result.report_total_power_w)) {
      throw std::runtime_error("Non-finite total power in dataset");
    }
    // A quiet interval is a valid zero RHS and still needs a solve.
    if (result.instances.empty() || (result.matched_total_power_w <= 0.0 && result.report_total_power_w > 0.0)) {
      throw std::runtime_error("No non-zero Instance power matched the DEF design.");
    }
    const double coverage = result.coveragePercent();
    if (coverage < 95.0) {
      throw std::runtime_error("Instance power coverage is below 95%: " + std::to_string(coverage) + "%");
    }
    return result;
  } catch (const std::exception& error) {
    throw std::runtime_error("Power window " + std::to_string(window.index) + " (" + power_path.string() + "): " + error.what());
  }
}

}  // namespace iemir
