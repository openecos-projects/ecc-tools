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
 * @file ClockCellPolicyTiming.cc @brief Timing calibration over the active clock-cell pool. */
#include "ClockCellPolicyTiming.hh"

#include <algorithm>
#include <string>
#include <vector>

namespace icts {
namespace {

struct PoolCalibration
{
  std::span<const DriverMaster> drivers;
  std::span<const ClockCellCandidate> pool;
  const ClockCellPolicyResult* policy;
  bool timing_pool;
  const ClockRouteSegmentRc* rc;
  double cap_limit_pf;
  double slew_limit_ns;
  std::optional<double> design_slew_ns;
};

auto calibratePool(const PoolCalibration& input) -> std::optional<StageTimingModel>
{
  std::vector<std::string> active_masters;
  active_masters.reserve(input.pool.size());
  for (const auto& candidate : input.pool) {
    active_masters.push_back(candidate.name);
  }
  if (input.timing_pool) {
    for (const auto& candidate : input.policy->leakage_recovery_pool) {
      const bool same_stage = std::ranges::any_of(input.policy->timing_active_pool, [&](const auto& active) -> bool {
        return active.metrics.area_um2 == candidate.metrics.area_um2 && active.metrics.delay_ns == candidate.metrics.delay_ns
               && active.metrics.slew_ns == candidate.metrics.slew_ns;
      });
      if (same_stage) {
        active_masters.push_back(candidate.name);
      }
    }
  }
  std::vector<DriverMaster> filtered;
  std::size_t covered = 0U;
  for (const auto& driver : input.drivers) {
    const bool discovered
        = std::ranges::any_of(input.policy->discovered, [&](const auto& candidate) -> bool { return candidate.name == driver.liberty.cell_master; });
    covered += discovered ? 1U : 0U;
    if (std::ranges::find(active_masters, driver.liberty.cell_master) != active_masters.end()) {
      filtered.push_back(driver);
    }
  }
  if (covered != input.drivers.size() || filtered.empty()) {
    return StageTimingModel::calibrate(input.drivers, *input.rc, input.cap_limit_pf, input.slew_limit_ns, input.design_slew_ns);
  }
  return StageTimingModel::calibrate(filtered, *input.rc, input.cap_limit_pf, input.slew_limit_ns, input.design_slew_ns);
}

}  // namespace

auto CalibrateTimingActivePool(std::span<const DriverMaster> drivers, const ClockCellPolicyResult& policy, const ClockRouteSegmentRc& rc, double cap_limit_pf,
                               double slew_limit_ns, std::optional<double> design_slew_ns) -> std::optional<StageTimingModel>
{
  return calibratePool({drivers, policy.timing_active_pool, &policy, true, &rc, cap_limit_pf, slew_limit_ns, design_slew_ns});
}

auto CalibrateTimingRecoveryPool(std::span<const DriverMaster> drivers, const ClockCellPolicyResult& policy, const ClockRouteSegmentRc& rc, double cap_limit_pf,
                                 double slew_limit_ns, std::optional<double> design_slew_ns) -> std::optional<StageTimingModel>
{
  return calibratePool({drivers, policy.leakage_recovery_pool, &policy, false, &rc, cap_limit_pf, slew_limit_ns, design_slew_ns});
}
}  // namespace icts
