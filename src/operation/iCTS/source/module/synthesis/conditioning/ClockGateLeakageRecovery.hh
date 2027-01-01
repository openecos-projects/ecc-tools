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
 * @file ClockGateLeakageRecovery.hh @brief Certified monotonic leakage recovery contract. */
#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "data_manager/policy/ClockCellPolicy.hh"

namespace icts {

struct LeakageRecoveryMargins
{
  double setup_slack_ns = 0.0;
  double hold_slack_ns = 0.0;
  double pulse_margin_ns = 0.0;
  double slew_margin_ns = 0.0;
  double cap_margin_pf = 0.0;
  bool setup_available = true;
  bool hold_available = true;
  bool pulse_available = true;
  bool slew_available = true;
  bool cap_available = true;

  auto available() const -> bool { return setup_available && hold_available && pulse_available && slew_available && cap_available; }
  auto positive() const -> bool
  {
    return available() && setup_slack_ns > 0.0 && hold_slack_ns > 0.0 && pulse_margin_ns > 0.0 && slew_margin_ns > 0.0 && cap_margin_pf > 0.0;
  }
};

struct LeakageRecoveryResult
{
  bool accepted = false;
  std::string selected_master;
  std::size_t attempted = 0U;
};

using LeakageSwapCertifier = std::function<bool(const std::string&)>;

struct ClockGateLeakageRecoveryRequest
{
  std::string instance_name;
  std::size_t clock_index = 0U;
  bool dont_touch = false;
  bool size_only = false;
  bool placement_locked = false;
  ClockCellCandidate current;
  std::vector<ClockCellCandidate> candidates;
  LeakageRecoveryMargins margins;
  LeakageSwapCertifier certify;
  std::function<bool(const ClockCellCandidate&)> candidate_filter;
};

struct ClockGateLeakageRecoveryStats
{
  std::size_t total_gates = 0U;
  std::size_t skipped_dont_touch = 0U;
  std::size_t attempted = 0U;
  std::size_t accepted = 0U;
  std::map<std::string, std::size_t> rejected_by_reason;
  double leakage_before = 0.0;
  double leakage_after = 0.0;
};

struct LeakageSwapProposal
{
  std::size_t request_index = 0U;
  std::size_t clock_index = 0U;
  std::string instance_name;
  std::string master;
};

struct LeakageBatchCertification
{
  bool accepted = false;
  std::string reason;
};

using LeakageBatchCertifier = std::function<LeakageBatchCertification(std::span<const LeakageSwapProposal>)>;

auto RecoverClockGateLeakage(const ClockCellCandidate& current, std::span<const ClockCellCandidate> candidates, const LeakageRecoveryMargins& margins,
                             const LeakageSwapCertifier& certify) -> LeakageRecoveryResult;
auto RunClockGateLeakageRecovery(std::span<const ClockGateLeakageRecoveryRequest> requests) -> ClockGateLeakageRecoveryStats;
auto RunClockGateLeakageRecoveryBatch(std::span<const ClockGateLeakageRecoveryRequest> requests, const LeakageBatchCertifier& certify)
    -> ClockGateLeakageRecoveryStats;

}  // namespace icts

namespace icts::optimization {

auto makeClockGateLeakageRecoveryTestRequests() -> std::vector<icts::ClockGateLeakageRecoveryRequest>;

}  // namespace icts::optimization
