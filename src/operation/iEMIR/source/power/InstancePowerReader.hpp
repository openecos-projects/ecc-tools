// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <ios>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "PowerDataset.hpp"

namespace iemir {

void validateSupplyGroundPins(const std::map<std::string, std::string>& supply_ground_pins);

struct InstancePowerWindow
{
  ecc::PowerMode mode = ecc::PowerMode::kAverage;
  std::size_t index = 0;
  double begin_ns = 0.0;
  double end_ns = 0.0;
  std::streamoff offset = -1;
  std::size_t line_number = 0;
  std::size_t row_count = 0;
};

struct InstancePowerRecord
{
  std::string instance_name;
  double voltage = 0.0;
  double internal_power = 0.0;
  double switching_power = 0.0;
  double leakage_power = 0.0;
  std::string power_pin;
  std::string ground_pin;

  double totalPower() const { return internal_power + switching_power + leakage_power; }
  double averageCurrent() const { return totalPower() / voltage; }
};

class InstancePowerStream
{
 public:
  InstancePowerStream(const std::string& file_path, std::vector<InstancePowerWindow> windows,
                      std::map<std::string, std::string> supply_ground_pins = {});
  ~InstancePowerStream();

  InstancePowerStream(const InstancePowerStream&) = delete;
  InstancePowerStream& operator=(const InstancePowerStream&) = delete;
  InstancePowerStream(InstancePowerStream&&) noexcept;
  InstancePowerStream& operator=(InstancePowerStream&&) noexcept;

  std::size_t windowCount() const;
  const std::vector<InstancePowerWindow>& windows() const;
  bool hasNext() const;
  std::vector<InstancePowerRecord> readNext(InstancePowerWindow* out_window = nullptr);

 private:
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

class InstancePowerReader
{
 public:
  // Scan the time columns once and retain offsets, never the whole waveform.
  static std::vector<InstancePowerWindow> readWindowIndex(const std::string& file_path);
  static std::vector<InstancePowerRecord> read(const std::string& file_path, const InstancePowerWindow& window,
                                               const std::map<std::string, std::string>& supply_ground_pins = {});
  static InstancePowerStream openStream(const std::string& file_path, const std::vector<InstancePowerWindow>& windows,
                                        const std::map<std::string, std::string>& supply_ground_pins = {});
};

}  // namespace iemir
