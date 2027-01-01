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
 * @file ClockCellPolicy.hh
 * @brief Structural cell policy and separate timing and recovery Pareto frontiers.
 */

#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace icts {

class Config;
class Wrapper;

enum class ClockCellRole
{
  kBuffer,
  kInverter,
  kClockGate,
};

enum class ClockInstanceAuthority
{
  kMutable,
  kSizeOnly,
  kDontTouch,
};

struct ClockCellMetrics
{
  double drive_limit = 0.0;
  std::array<double, 2U> delay_ns{};
  std::array<double, 2U> slew_ns{};
  std::vector<double> delay_samples_ns;
  std::vector<double> slew_samples_ns;
  double input_pin_cap_pf = 0.0;
  double area_um2 = 0.0;
  double leakage = 0.0;
  bool characterized = false;
};

struct ClockCellCandidate
{
  std::string name;
  std::string family_key;
  std::string source_class;
  std::string threshold_voltage_group;
  ClockCellRole role = ClockCellRole::kBuffer;
  ClockCellMetrics metrics;
  bool dont_use = false;
};

struct ClockCellPolicyConfig
{
  std::set<std::string> clock_buffer_types;
  std::set<std::string> clock_inverter_types;
  std::set<std::string> clock_gate_types;
  std::vector<std::string> vt_class_order;
};

struct ClockCellPolicyDecision
{
  std::string name;
  std::string status;
  std::string reason;
};

struct ClockCellPolicyResult
{
  std::vector<ClockCellCandidate> discovered;
  std::vector<ClockCellCandidate> timing_active_pool;
  std::vector<ClockCellCandidate> leakage_recovery_pool;
  std::vector<ClockCellCandidate> timing_frontier;
  std::vector<ClockCellCandidate> recovery_frontier;
  std::vector<ClockCellPolicyDecision> decisions;
};

class ClockCellPolicy final
{
 public:
  static auto build(const std::vector<ClockCellCandidate>& candidates, const ClockCellPolicyConfig& config) -> ClockCellPolicyResult;

  static auto structurallyEquivalent(const ClockCellCandidate& lhs, const ClockCellCandidate& rhs) -> bool;
  static auto timingDominates(const ClockCellCandidate& lhs, const ClockCellCandidate& rhs) -> bool;
  static auto recoveryDominates(const ClockCellCandidate& lhs, const ClockCellCandidate& rhs) -> bool;
  static auto lowerLeakageCandidates(const ClockCellCandidate& current, const ClockCellPolicyResult& result) -> std::vector<ClockCellCandidate>;
  static auto mayEdit(ClockInstanceAuthority authority, bool topology_change) -> bool;

 private:
  static auto frontier(const std::vector<ClockCellCandidate>& candidates, bool recovery) -> std::vector<ClockCellCandidate>;
};

auto BuildClockCellPolicy(Wrapper& wrapper, const Config& config) -> ClockCellPolicyResult;

}  // namespace icts
