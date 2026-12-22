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
#include "SupplyBinding.hpp"

namespace iemir {

struct GenericLoad
{
  double voltage_v = 0.0;
  double current_a = 0.0;
  // Set when the instance connects to a single unambiguous DEF POWER net.
  std::string power_net;
};

struct SupplyLoad
{
  std::string power_pin;
  std::string ground_pin;
  double voltage_v = 0.0;
  double current_a = 0.0;
  std::string power_net;
  std::string ground_net;
};

using InstanceLoad = std::variant<GenericLoad, std::vector<SupplyLoad>>;

struct FrameLoads
{
  InstancePowerWindow window;
  std::map<uint64_t, InstanceLoad> instances;
  std::map<std::string, double> net_source_voltages_v;
  std::size_t unknown_records = 0;
  std::size_t unknown_positive_records = 0;
  double unknown_positive_power_w = 0.0;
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
  void verify(const InstancePowerWindow& window, const FrameLoads& loads, const Design& design);
  void reset() { _baseline.clear(); }

 private:
  struct SupplySignature
  {
    std::string ground_pin;
    std::string power_net;
    std::string ground_net;
    double voltage_v = 0.0;
    bool operator==(const SupplySignature&) const = default;
  };
  std::map<std::pair<uint64_t, std::string>, SupplySignature> _baseline;
};

FrameLoads mapPowerRecords(const Design& design, const PGConnectivityIndex& connectivity,
                           const InstancePowerWindow& window, const std::vector<InstancePowerRecord>& records,
                           const std::filesystem::path& power_path,
                           const std::map<std::string, std::string>& supply_ground_nets = {},
                           SupplyConsistencyTracker* tracker = nullptr);

}  // namespace iemir
