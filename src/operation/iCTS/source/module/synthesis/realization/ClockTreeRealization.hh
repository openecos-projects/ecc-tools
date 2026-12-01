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
 * @file ClockTreeRealization.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-26
 * @brief Clock-tree realization helper for committing synthesized CTS objects.
 */

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace icts {
struct ClockPropagationArc;
}

namespace icts {
class Clock;
}

namespace icts {

class Design;
class Inst;
class Net;
class Pin;
enum class SinkDomainKind;

struct ClockSinkPartitionOutput
{
  std::vector<Pin*> macro_sinks;
  std::vector<Pin*> regular_sinks;
};

struct ClockSynthesisFrontier
{
  bool has_traced_topology = false;
  std::vector<Pin*> top_level_traced_inputs;
  std::vector<Pin*> uncovered_terminal_loads;
  std::vector<Pin*> pins;

  auto hasTracedTopology() const -> bool { return has_traced_topology; }
  auto isFullyCoveredTracedTopology() const -> bool { return has_traced_topology && uncovered_terminal_loads.empty(); }
};

struct NetConnectionInput
{
  Net* net = nullptr;
  Pin* driver = nullptr;
  std::vector<Pin*> loads;
};

struct InsertedObjectCommitInput
{
  Design* design = nullptr;
  Clock* clock = nullptr;
  std::vector<std::unique_ptr<Inst>>* inserted_insts = nullptr;
  std::vector<std::unique_ptr<Pin>>* inserted_pins = nullptr;
  std::vector<std::unique_ptr<Net>>* inserted_nets = nullptr;
  std::vector<ClockPropagationArc>* propagation_arcs = nullptr;
};

class ClockTreeRealization
{
 public:
  ClockTreeRealization() = delete;

  static auto partitionClockSinks(const std::vector<Pin*>& sinks) -> ClockSinkPartitionOutput;
  static auto deriveSynthesisFrontier(const Clock& clock, unsigned max_fanout) -> ClockSynthesisFrontier;
  static auto makeSinkDomainPrefix(const Clock& clock, std::size_t clock_index, SinkDomainKind sink_domain) -> std::string;
  static auto reconnectNet(const NetConnectionInput& input) -> void;
  static auto restoreSynthesizedSubtreesToParentNets(Clock& clock) -> void;
  static auto commitInsertedObjects(const InsertedObjectCommitInput& input) -> bool;
};

}  // namespace icts
