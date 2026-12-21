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
 * @file ClockQORMetricCollector.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Clock-net QoR metric roles, measurements, and collector contracts.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <unordered_set>
#include <vector>

#include "design/ClockDAG.hh"
#include "evaluation/metrics/QOREvaluation.hh"

namespace icts {

class Clock;
class Config;
class Inst;
class Net;
class Wrapper;
struct ClockPropagationArc;

namespace qor_evaluation {

enum class ClockNetRole
{
  kSourceToRoot,
  kTrunk,
  kLeaf
};

struct ClockNetMeasurement
{
  ClockNetRole role = ClockNetRole::kTrunk;
  int64_t wirelength_dbu = 0;
  int64_t hpwl_dbu = 0;
};

struct ClockNetMeasurementInput
{
  const Config* config = nullptr;
  Wrapper* wrapper = nullptr;
  Net* net = nullptr;
  ClockNetRole role = ClockNetRole::kTrunk;
};

enum class ClockCellMetricIssue
{
  kNone,
  kMissingPropagationArc,
  kPropagationInstMismatch,
  kPropagationInputPinMismatch,
  kCellMasterUnavailable,
  kCellAreaUnavailable,
  kInputPinCapacitanceUnavailable,
};

struct ClockCellMetricStatus
{
  ClockCellMetricIssue issue = ClockCellMetricIssue::kNone;

  auto ok() const -> bool { return issue == ClockCellMetricIssue::kNone; }
};

auto ClearStatistics(Qor& statistics) -> void;
auto ClearSummary(QorSummary& summary) -> void;
auto AppendPathDepthStats(const ClockDAG::PathBufferStats& path_stats, QorSummary& summary) -> void;
auto ClassifyClockNet(const Clock& clock, const Net* net, const std::unordered_set<const Pin*>& clock_loads) -> ClockNetRole;
auto ClockCellMetricIssueName(ClockCellMetricIssue issue) -> const char*;
auto AccumulateInstStatistics(Wrapper& wrapper, const Inst& inst, const ClockPropagationArc* propagation_arc, Qor& statistics) -> ClockCellMetricStatus;
auto MeasureClockNet(const ClockNetMeasurementInput& input) -> std::optional<ClockNetMeasurement>;
auto AppendClockNetStatistics(const std::vector<ClockNetMeasurement>& measurements, int32_t dbu_per_um, QorSummary& summary, Qor& statistics) -> void;
}  // namespace qor_evaluation
}  // namespace icts
