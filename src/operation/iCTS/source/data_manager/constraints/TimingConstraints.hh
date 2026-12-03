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
 * @file TimingConstraints.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-05
 * @brief Owned SDC clock, event, and timing-exception facts in nanoseconds.
 */

#pragma once

#include <array>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace icts {

enum class SdcObjectKind
{
  kPort,
  kPin,
  kNet,
  kClock,
  kUnknown,
};

struct SdcObjectRef
{
  SdcObjectKind kind = SdcObjectKind::kUnknown;
  std::string name = "";

  auto operator==(const SdcObjectRef&) const -> bool = default;
};

struct SdcClockDecl
{
  enum class Kind
  {
    kPrimary,
    kGenerated,
  };

  Kind kind = Kind::kPrimary;
  std::string clock_name = "";
  std::vector<SdcObjectRef> targets;
  std::vector<SdcObjectRef> generated_sources;
  std::string master_clock_name = "";
  double period_ns = 0.0;
  bool period_resolved = false;
  double divide_by = 1.0;
  double multiply_by = 1.0;
  bool invert = false;
  bool preinvert = false;
  bool is_virtual = false;
  // Alternating rise/fall edges. Generated waveforms remain unresolved until
  // their source clock has been identified by the timing graph when necessary.
  std::vector<double> waveform_ns;
  std::vector<double> generated_edges;
  std::vector<double> generated_edge_shifts_ns;
  bool waveform_resolved = false;
  bool divide_by_explicit = false;
  bool multiply_by_explicit = false;
  bool combinational = false;
  bool add = false;
  std::optional<double> duty_cycle_percent = std::nullopt;

  auto operator==(const SdcClockDecl&) const -> bool = default;
};

enum class SdcCaseValue
{
  kZero,
  kOne,
  kRise,
  kFall,
  kStatic,
  kNone,
};

struct SdcCaseAnalysis
{
  SdcCaseValue value = SdcCaseValue::kZero;
  std::vector<SdcObjectRef> objects;

  auto operator==(const SdcCaseAnalysis&) const -> bool = default;
};

enum class SdcTransition
{
  kBoth,
  kRise,
  kFall,
};

struct SdcClockTransition
{
  std::vector<SdcObjectRef> clocks;
  double value_ns = 0.0;
  SdcTransition transition = SdcTransition::kBoth;
  bool min = true;
  bool max = true;

  auto operator==(const SdcClockTransition&) const -> bool = default;
};

// Native STA electrical constraint facts. Object names and scopes are already bound
// by iSTA; consumers must not interpret them as Tcl queries or wildcard patterns.
enum class SdcElectricalRule
{
  kFanout,
  kTransition,
  kCapacitance,
};

enum class SdcElectricalScope
{
  kDesign,
  kPort,
  kPin,
  kLibPin,
  kClock,
};

struct SdcElectricalLimit
{
  SdcElectricalRule rule = SdcElectricalRule::kFanout;
  SdcElectricalScope scope = SdcElectricalScope::kDesign;
  std::string object_name;
  double value = 0.0;
  bool clock_path = false;
  SdcTransition transition = SdcTransition::kBoth;
  bool force = false;

  auto operator==(const SdcElectricalLimit&) const -> bool = default;
};

enum class SdcConstraintStatusCode
{
  kOk,
  kMalformed,
  kUnsupported,
  kUnresolvedReference,
  kFileError,
};

struct SdcConstraintIssue
{
  SdcConstraintStatusCode code = SdcConstraintStatusCode::kOk;
  std::string command = "";
  std::string detail = "";

  auto operator==(const SdcConstraintIssue&) const -> bool = default;
};

struct SdcClockData
{
  bool edit_constraints_resolved = false;
  std::set<std::string> dont_touch_insts;
  std::set<std::string> size_only_insts;
  std::set<std::string> dont_touch_nets;
  std::set<std::string> constrained_nets;
  std::vector<SdcClockDecl> clocks;
  std::vector<SdcCaseAnalysis> case_analyses;
  std::vector<std::string> diagnostics;
  std::vector<SdcClockTransition> clock_transitions;
  std::vector<SdcObjectRef> propagated_clocks;
  std::vector<SdcElectricalLimit> electrical_limits;
  // Issues that make the clock model iCTS consumes unusable. These alone decide `status`.
  SdcConstraintStatusCode status = SdcConstraintStatusCode::kOk;
  std::vector<SdcConstraintIssue> issues;
  // SDC constructs outside iCTS's remit, as "command:detail" lines. A command iCTS
  // does not recognize belongs here: its values are never read, so failing to parse it
  // cannot degrade the clock model. Reported once by the reader; never fatal.
  std::vector<std::string> ignored;
  std::array<double, 2U> main_slew_range{};

  auto operator==(const SdcClockData&) const -> bool = default;
  [[nodiscard]] auto ok() const -> bool { return status == SdcConstraintStatusCode::kOk; }
};

}  // namespace icts
