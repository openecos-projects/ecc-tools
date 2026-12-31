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
#include <cstdint>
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
  kCell,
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
  double setup_uncertainty_ns = 0.0;
  double hold_uncertainty_ns = 0.0;

  std::array<std::array<double, 2U>, 2U> source_latency_ns{};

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

struct SdcIoDelay
{
  SdcObjectRef port;
  std::string clock_name;
  std::optional<SdcObjectRef> reference_pin;
  std::string group_path;
  double delay_ns = 0.0;
  SdcTransition transition = SdcTransition::kBoth;
  SdcTransition clock_transition = SdcTransition::kRise;
  bool input = true;
  bool minimum = false;
  bool level_sensitive = false;
  bool network_latency_included = false;
  bool source_latency_included = false;

  auto operator==(const SdcIoDelay&) const -> bool = default;
};

enum class SdcExceptionType
{
  kFalsePath,
  kMaxDelay,
  kMinDelay,
  kMulticycle,
};

struct SdcExceptionThrough
{
  std::vector<SdcObjectRef> objects;
  SdcTransition transition = SdcTransition::kBoth;

  auto operator==(const SdcExceptionThrough&) const -> bool = default;
};

struct SdcPathException
{
  SdcExceptionType type = SdcExceptionType::kFalsePath;
  std::vector<SdcObjectRef> from_objects;
  std::vector<SdcExceptionThrough> through;
  std::vector<SdcObjectRef> to_objects;
  SdcTransition from_transition = SdcTransition::kBoth;
  SdcTransition to_transition = SdcTransition::kBoth;
  std::optional<int32_t> setup_multiplier;
  std::optional<int32_t> hold_multiplier;
  double delay_ns = 0.0;
  bool setup = true;
  bool hold = true;
  bool rise = true;
  bool fall = true;
  bool ignore_clock_latency = false;
  bool probe = false;
  bool setup_use_end_clock = true;
  bool hold_use_end_clock = false;
  std::string comment;

  auto operator==(const SdcPathException&) const -> bool = default;
};

enum class SdcClockGroupType
{
  kAsynchronous,
  kLogicallyExclusive,
  kPhysicallyExclusive,
  kExclusive,
};

struct SdcClockGroup
{
  std::vector<std::set<std::string>> groups;
  SdcClockGroupType type = SdcClockGroupType::kAsynchronous;
  bool allow_paths = false;
  std::string name;
  std::string comment;

  auto operator==(const SdcClockGroup&) const -> bool = default;
};

struct SdcClockUncertainty
{
  std::set<std::string> from_clocks;
  std::set<std::string> to_clocks;
  SdcTransition from_transition = SdcTransition::kBoth;
  SdcTransition to_transition = SdcTransition::kBoth;
  double value_ns = 0.0;
  bool setup = true;
  bool hold = true;

  auto operator==(const SdcClockUncertainty&) const -> bool = default;
};

struct SdcPinUncertainty
{
  SdcObjectRef pin;
  std::string clock_name;
  std::optional<double> setup_ns;
  std::optional<double> hold_ns;

  auto operator==(const SdcPinUncertainty&) const -> bool = default;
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

enum class SdcDerateDelayKind : std::uint8_t
{
  kCell,
  kNet,
  kCheck,
};

enum class SdcDerateObjectKind : std::uint8_t
{
  kDesign,
  kHierarchy,
  kLibCell,
  kCell,
  kNet,
};

struct SdcTimingDerate
{
  bool early = false;
  bool clock_path = false;
  SdcTransition transition = SdcTransition::kBoth;
  SdcDerateDelayKind delay_kind = SdcDerateDelayKind::kCell;
  SdcDerateObjectKind object_kind = SdcDerateObjectKind::kDesign;
  std::string object_name;
  double factor = 1.0;
  bool increment = false;

  auto operator==(const SdcTimingDerate&) const -> bool = default;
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
  std::set<std::string> input_delay_ports;
  std::vector<SdcClockDecl> clocks;
  std::vector<SdcCaseAnalysis> case_analyses;
  std::vector<std::string> diagnostics;
  std::vector<SdcClockTransition> clock_transitions;
  std::vector<SdcIoDelay> io_delays;
  std::vector<SdcPathException> path_exceptions;
  std::vector<SdcClockGroup> clock_groups;
  std::vector<SdcClockUncertainty> clock_uncertainties;
  std::vector<SdcPinUncertainty> pin_uncertainties;
  std::vector<SdcObjectRef> propagated_clocks;
  std::vector<SdcElectricalLimit> electrical_limits;
  std::vector<SdcTimingDerate> timing_derates;
  // Issues that make the clock model iCTS consumes unusable. These alone decide `status`.
  SdcConstraintStatusCode status = SdcConstraintStatusCode::kOk;
  std::vector<SdcConstraintIssue> issues;
  // SDC constructs outside iCTS's remit, as "command:detail" lines. A command iCTS
  // does not recognize belongs here: its values are never read, so failing to parse it
  // cannot degrade the clock model. Reported once by the reader; never fatal.
  std::vector<std::string> ignored;
  std::array<double, 2U> main_slew_range{};

  std::array<std::array<double, 2U>, 2U> clock_path_derate{{{1.0, 1.0}, {1.0, 1.0}}};
  std::array<std::array<double, 2U>, 2U> data_path_derate{{{1.0, 1.0}, {1.0, 1.0}}};

  auto operator==(const SdcClockData&) const -> bool = default;
  [[nodiscard]] auto ok() const -> bool { return status == SdcConstraintStatusCode::kOk; }
};

}  // namespace icts
