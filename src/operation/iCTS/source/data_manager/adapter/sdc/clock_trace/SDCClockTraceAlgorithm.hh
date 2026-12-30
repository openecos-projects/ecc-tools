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
 * @file SDCClockTraceAlgorithm.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief SDC clock trace traversal, ownership, and report helper declarations.
 */

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ClockTrace.hh"
#include "ClockTraceNetlist.hh"

struct LibertyExpr;

namespace eccdb {
class LibCell;
class LibPort;
}  // namespace eccdb

namespace icts::clock_trace {

inline constexpr std::size_t kTraceNetVisitLimit = 200000U;
inline constexpr std::size_t kTraceDepthLimit = 512U;

struct NetPins
{
  const TracePin* driver = nullptr;
  std::vector<const TracePin*> loads;
  std::vector<const TracePin*> all_pins;
};

struct ClockSinkStats
{
  std::size_t sequential_clock_sinks = 0U;
  std::size_t macro_clock_sinks = 0U;
};

struct TraceNode
{
  const TraceNet* net = nullptr;
  std::string path;
  std::size_t depth = 0U;
  std::vector<ClockTracePropagationStep> propagation_steps;
};

struct TraceTransition
{
  const TraceNet* net = nullptr;
  std::string path_step;
  std::string reason;
  std::optional<ClockTracePropagationStep> propagation_step;
};

struct CaseConstraintSet
{
  std::set<std::string> pin_names;
  std::set<std::string> net_names;
  std::map<std::string, std::optional<bool>> pin_values;
  std::map<std::string, std::optional<bool>> net_values;
};

struct ClockDeclView
{
  std::string clock_kind;
  std::string master_clock_name;
  std::set<std::string> sdc_target_net_names;
};

auto NetName(const TraceNet* net) -> std::string;
auto TermName(const TracePin* pin) -> std::string;
auto PinFullName(const TracePin* pin) -> std::string;
auto PinDisplayName(const TracePin* pin) -> std::string;
auto CollectNetPins(const TraceNet* net) -> NetPins;
auto IsInputLike(const TracePin* pin) -> bool;
auto IsOutputLike(const TracePin* pin) -> bool;
auto FindLibCell(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceInstance* inst) -> eccdb::LibCell*;
auto FindLibPort(eccdb::LibCell* lib_cell, const TracePin* pin) -> eccdb::LibPort*;
auto IsSequentialCell(const TraceInstance* inst, eccdb::LibCell* lib_cell) -> bool;
auto IsClockSinkPin(const TracePin* pin, eccdb::LibCell* lib_cell) -> bool;
auto IsMacroClockSinkPin(const TracePin* pin, eccdb::LibCell* lib_cell) -> bool;
auto CountDirectClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> ClockSinkStats;
auto CountDirectClockSinksForOwnership(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> ClockSinkStats;
auto IsClockTarget(const ClockSinkStats& stats) -> bool;
auto TargetKind(const ClockSinkStats& stats) -> std::string;
auto ClockKindName(const SdcClockDecl& clock) -> std::string;
auto MasterClockName(const SdcClockDecl& clock) -> std::string;
auto DominanceForRecord(const ClockTraceRecord& record, const std::string& clock_kind) -> std::string;
auto ResolveInstPinByLibPort(const TraceInstance* inst, eccdb::LibPort* lib_port) -> const TracePin*;

auto ObjectKindName(SdcObjectKind kind) -> std::string;
auto ResolvePortNet(const ClockTraceNetlist& design, const std::string& port_name) -> const TraceNet*;
auto ResolvePinNet(const ClockTraceNetlist& design, const std::string& pin_name) -> const TraceNet*;
auto ResolveRefNets(const ClockTraceNetlist& design, const SdcObjectRef& ref) -> std::vector<const TraceNet*>;
auto BuildCaseConstraintSet(const ClockTraceNetlist& design, const SdcClockData& clock_data) -> CaseConstraintSet;
using ClockBoundaryOwners = std::unordered_map<const TraceNet*, std::unordered_set<std::string>>;
auto BuildGeneratedBoundaryOwners(const ClockTraceNetlist& design, const SdcClockData& clock_data) -> ClockBoundaryOwners;
auto TraceClock(const SdcLibertyCellLookup& liberty_cell_lookup, const ClockTraceNetlist& design, const SdcClockDecl& clock,
                const CaseConstraintSet& case_constraints, const ClockBoundaryOwners& generated_boundary_owner_by_net) -> std::vector<ClockTraceRecord>;

auto BuildClockDeclViews(const ClockTraceNetlist& design, const SdcClockData& clock_data) -> std::map<std::string, ClockDeclView>;
auto AnnotateRecordOwnership(ClockTraceRecord& record, const std::map<std::string, ClockDeclView>& clock_view_by_name) -> void;
auto CollectTracedNetNames(const std::vector<ClockTraceRecord>& records) -> std::set<std::string>;
auto CollectUnownedClockLikeRecords(const SdcLibertyCellLookup& liberty_cell_lookup, const ClockTraceNetlist& design,
                                    const std::vector<ClockTraceRecord>& records, std::size_t workers) -> std::vector<ClockTraceRecord>;

}  // namespace icts::clock_trace
