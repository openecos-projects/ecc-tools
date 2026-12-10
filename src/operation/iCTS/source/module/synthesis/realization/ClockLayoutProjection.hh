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
 * @file ClockLayoutProjection.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-29
 * @brief CTS clock layout projection construction helper.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "design/ClockLayout.hh"
#include "synthesis/model/ClockBuildResult.hh"

namespace icts {

class Clock;
class Design;
class Net;
class Pin;
class Wrapper;

struct ClockLayoutGeometryStatus
{
  bool success = false;
  std::string failure_reason;

  auto ok() const -> bool { return success; }
};

// Journals projection updates to existing clock records in edit order.
class ClockLayoutJournal
{
 public:
  ClockLayoutJournal() = default;
  ~ClockLayoutJournal() { rollback(); }
  ClockLayoutJournal(const ClockLayoutJournal&) = delete;
  auto operator=(const ClockLayoutJournal&) -> ClockLayoutJournal& = delete;

  auto reserveNets(std::size_t count) -> void { _nets.reserve(_nets.size() + count); }
  auto record(ClockLayoutInst& inst) -> void;
  auto record(std::vector<ClockLayoutNet>& nets, std::size_t original, std::size_t retained, bool removed) -> void;
  auto rollback() noexcept -> void;
  auto commit() noexcept -> void;

 private:
  struct NetEdit
  {
    std::vector<ClockLayoutNet>* nets;
    std::size_t slot;
    bool removed;
    ClockLayoutNet before;
  };
  std::vector<std::pair<ClockLayoutInst*, ClockLayoutInst>> _insts;
  std::vector<NetEdit> _nets;
};

class ClockLayoutProjection
{
 public:
  ClockLayoutProjection() = delete;

  // Rebuild projections from the current authoritative Pin coordinates. Failure
  // preserves the old projection; zero-length coincident nets remain valid.
  // When given, previous_design is the authority for existing projection segments.
  static auto refreshNetGeometry(ClockLayout& clock_layout, const Design& design, const Design* previous_design = nullptr,
                                 std::unordered_set<std::string>* dirty_rc_nets = nullptr, const std::unordered_set<std::string>* edited_nets = nullptr,
                                 ClockLayoutJournal* journal = nullptr) -> ClockLayoutGeometryStatus;
  // Project preserved input nets as well as the newly built trees. Missing
  // generated nets remain an error. The previous design can also contain synthesized nets.
  static auto appendPreservedInputNets(ClockLayout& layout, const Design& design, const Design& previous, const Wrapper& wrapper) -> ClockLayoutGeometryStatus;

  static auto appendSinkInsts(ClockLayout& clock_layout, const Clock& clock, std::size_t clock_index, const std::vector<Pin*>& sinks,
                              SinkDomainKind sink_domain) -> void;
  static auto makeMergeDomainLayout(const Clock& clock, std::size_t clock_index, SinkDomainKind sink_domain, const ClockBuildResult& synthesis_build)
      -> ClockLayout;
  static auto merge(ClockLayout& target, const ClockLayout& source) -> void;

  // Keep replacement slots across a sequence of layout fragments.
  class Merger
  {
   public:
    explicit Merger(ClockLayout& target) : _target(target) {}
    auto merge(const ClockLayout& source) -> void;

   private:
    ClockLayout& _target;
    std::unordered_map<std::size_t, std::unordered_map<std::string, std::size_t>> _net_slots;
  };
};

}  // namespace icts
