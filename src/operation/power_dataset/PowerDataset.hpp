// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <filesystem>
#include <stdexcept>
#include <string_view>

namespace ecc {

enum class PowerMode
{
  kAverage,
  kWindowed
};

inline std::string_view powerModeName(PowerMode mode)
{
  switch (mode) {
    case PowerMode::kAverage:
      return "average";
    case PowerMode::kWindowed:
      return "windowed";
  }
  throw std::invalid_argument("Invalid power mode");
}

inline PowerMode parsePowerMode(std::string_view name)
{
  if (name == "average")
    return PowerMode::kAverage;
  if (name == "windowed")
    return PowerMode::kWindowed;
  throw std::invalid_argument("Power mode must be 'average' or 'windowed'");
}

// A dataset owns no tool state. Its file can be consumed after destroy_pw().
struct PowerDataset
{
  std::filesystem::path path;
  PowerMode mode;
  std::size_t window_count;
};

inline constexpr std::string_view kPowerColumns
    = "window_index\tbegin_time_ns\tend_time_ns\tinstance_name\tpower_pin\tground_pin\tvoltage_v\tinternal_power_w\tswitching_power_"
      "w\tleakage_power_w";

}  // namespace ecc
