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
 * @file ClockCellPolicyTiming.hh @brief Timing calibration over the active clock-cell pool. */
#pragma once

#include "ClockCellPolicy.hh"
#include "module/synthesis/model/StageTimingModel.hh"

namespace icts {
auto CalibrateTimingActivePool(std::span<const DriverMaster> drivers, const ClockCellPolicyResult& policy, const ClockRouteSegmentRc& rc, double cap_limit_pf,
                               double slew_limit_ns, std::optional<double> design_slew_ns = std::nullopt) -> std::optional<StageTimingModel>;
auto CalibrateTimingRecoveryPool(std::span<const DriverMaster> drivers, const ClockCellPolicyResult& policy, const ClockRouteSegmentRc& rc, double cap_limit_pf,
                                 double slew_limit_ns, std::optional<double> design_slew_ns = std::nullopt) -> std::optional<StageTimingModel>;
}  // namespace icts
