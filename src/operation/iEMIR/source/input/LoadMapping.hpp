// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "Design.hpp"
#include "InstancePowerReader.hpp"

namespace iemir {

struct GenericLoad
{
  double voltage_v = 0.0;
  double current_a = 0.0;
};

struct SupplyLoad
{
  std::string power_pin;
  std::string ground_pin;
  double voltage_v = 0.0;
  double current_a = 0.0;
};

using InstanceLoad = std::variant<GenericLoad, std::vector<SupplyLoad>>;

struct FrameLoads
{
  InstancePowerWindow window;
  std::map<uint64_t, InstanceLoad> instances;
  std::size_t unknown_records = 0;
  double report_total_power_w = 0.0;
  double matched_total_power_w = 0.0;

  double coveragePercent() const
  {
    return report_total_power_w > 0.0 ? 100.0 * (matched_total_power_w / report_total_power_w) : 100.0;
  }
};

class SupplyConsistencyTracker
{
 public:
  void verify(const InstancePowerWindow& window, const std::vector<InstancePowerRecord>& records);
  void reset() { _baseline.clear(); }

 private:
  std::map<std::pair<std::string, std::string>, std::pair<std::string, double>> _baseline;
};

FrameLoads mapPowerRecords(const Design& design, const InstancePowerWindow& window,
                           const std::vector<InstancePowerRecord>& records, const std::filesystem::path& power_path,
                           SupplyConsistencyTracker* tracker = nullptr);

}  // namespace iemir
