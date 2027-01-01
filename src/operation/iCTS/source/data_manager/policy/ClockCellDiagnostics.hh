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
 * @file ClockCellDiagnostics.hh @brief Structured policy diagnostics. */
#pragma once

#include "ClockCellPolicy.hh"

namespace icts {

struct ClockCellRecoverySummary
{
  std::size_t attempted = 0U;
  std::size_t accepted = 0U;
  std::size_t rejected = 0U;
  double leakage_before = 0.0;
  double leakage_after = 0.0;
};

void EmitClockCellPolicyDiagnostics(const ClockCellPolicyResult& result);
void EmitClockCellRecoveryDiagnostics(const ClockCellRecoverySummary& summary);

}  // namespace icts
