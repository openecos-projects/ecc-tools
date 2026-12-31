// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file FastSTAClockTiming.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief CTS fast STA slew, arrival, skew, and DMP timing records.
 */

#pragma once

#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "FastSTATypes.hh"

namespace icts {

enum class FastStaDmpAlgorithm
{
  kCap,
  kPi,
  kZeroNearCap
};

using FastStaPointIndex = std::uint32_t;
constexpr auto kInvalidFastStaPointIndex = std::numeric_limits<FastStaPointIndex>::max();

inline auto FastStaPointIndexOf(std::size_t index) -> FastStaPointIndex
{
  if (index >= kInvalidFastStaPointIndex) {
    throw std::length_error("FastSTA timing point index overflow");
  }
  return static_cast<FastStaPointIndex>(index);
}

struct FastStaTimingPoint
{
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  FastStaPointIndex launch_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex launch_clock_node_id = kInvalidFastStaPointIndex;
  // Physical launch insertion, including a separation-query delta, without event phase.
  double launch_clock_arrival_ns = 0.0;
  FastStaPointIndex driver_model_index = kInvalidFastStaPointIndex;
  FastStaPointIndex driver_arc_variant_index = kInvalidFastStaPointIndex;
  double driver_input_slew_ns = 0.0;
  FastStaPointIndex slew_driver_model_index = kInvalidFastStaPointIndex;
  FastStaPointIndex slew_driver_arc_variant_index = kInvalidFastStaPointIndex;
  double slew_driver_input_slew_ns = 0.0;
  FastStaPointIndex stage_input_node_id = kInvalidFastStaPointIndex;
  FastStaTransition launch_clock_transition = FastStaTransition::kRise;
  bool driver_is_launch : 1 = false;
  bool slew_driver_is_launch : 1 = false;
  bool launch_clock_pin_fall : 1 = false;
  bool has_launch_clock_pin_transition : 1 = false;
  bool valid = false;
  FastStaPointIndex window = 0U;
  // Owned by the context and shared by its transaction snapshots.
  const std::string* clock = nullptr;
  auto operator==(const FastStaTimingPoint&) const -> bool = default;

  [[nodiscard]] auto clockName() const -> const std::string&
  {
    static const std::string empty;
    return clock == nullptr ? empty : *clock;
  }
};

// Worst-slew propagation carries the waveform and source event. The
// arrival matrices keep the predecessor and Liberty model provenance.
struct FastStaClockWorstWaveform
{
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  double driver_input_slew_ns = 0.0;
  const std::string* clock = nullptr;
  FastStaTransition launch_clock_transition = FastStaTransition::kRise;
  bool valid = false;

  auto clockName() const -> const std::string&
  {
    static const std::string empty;
    return clock ? *clock : empty;
  }

  auto waveform() const -> FastStaTimingPoint
  {
    return {.arrival_ns = arrival_ns,
            .slew_ns = slew_ns,
            .driver_input_slew_ns = driver_input_slew_ns,
            .launch_clock_transition = launch_clock_transition,
            .valid = valid,
            .clock = clock};
  }
};

struct FastStaDmpDriverResult
{
  bool valid = false;
  bool driver_waveform_valid = false;
  FastStaDmpAlgorithm algorithm = FastStaDmpAlgorithm::kCap;
  FastStaTransition transition = FastStaTransition::kRise;
  std::string driver_library_name = "";
  double ceff_pf = 0.0;
  double gate_delay_ns = 0.0;
  double driver_slew_ns = 0.0;
  double driver_waveform_delay_ns = 0.0;
  // Raw pi slew in Liberty units, used to measure the load's incremental slew.
  double driver_waveform_slew_ns = 0.0;
  double ramp_start_ns = 0.0;
  double ramp_duration_ns = 0.0;
  double near_cap_pf = 0.0;
  double far_cap_pf = 0.0;
  double rpi_ns_per_pf = 0.0;
  double rd_ns_per_pf = 0.0;
  double input_threshold = 0.5;
  double output_threshold = 0.5;
  double slew_lower_threshold = 0.3;
  double slew_upper_threshold = 0.7;
  double slew_derate = 1.0;
  double pole1_per_ns = 0.0;
  double pole2_per_ns = 0.0;
  double zero1_per_ns = 0.0;
  double waveform_scale = 0.0;
  double waveform_offset = 0.0;
  double waveform_slope = 0.0;
  double first_pole_weight = 0.0;
  double second_pole_weight = 0.0;
  auto operator==(const FastStaDmpDriverResult&) const -> bool = default;
};

struct FastStaDmpLoadResult
{
  bool valid = false;
  double wire_delay_ns = 0.0;
  double load_slew_ns = 0.0;
};

}  // namespace icts
