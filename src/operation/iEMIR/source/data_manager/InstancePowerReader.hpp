// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************
#pragma once

#include "EMIRHeader.hpp"
#include "PowerDataset.hpp"

namespace iemir {

struct InstancePowerWindow
{
  ecc::PowerMode mode;
  std::size_t index;
  double begin_ns;
  double end_ns;
  std::streamoff offset;
  std::size_t line_number;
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

class InstancePowerReader
{
 public:
  // Scan the time columns once and retain offsets, never the whole waveform.
  static std::vector<InstancePowerWindow> readWindowIndex(const std::string& file_path);
  static std::vector<InstancePowerRecord> read(const std::string& file_path, const InstancePowerWindow& window,
                                               const std::map<std::string, std::string>& supply_ground_pins = {});
};

}  // namespace iemir
