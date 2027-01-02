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
 * @file FastSTABuilder.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief Initialization bridge from committed CTS state to a fast STA context.
 */

#pragma once

#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTATypes.hh"

namespace icts {
struct PreexistingClockEdits;
struct SdcClockData;
}  // namespace icts

namespace icts {

class ClockLayout;
class Design;
struct WrapperTimingGraph;

class FastStaBuilder
{
 public:
  FastStaBuilder() = delete;

  struct BuildResult
  {
    std::optional<FastStaContext> context = std::nullopt;
    std::string failure_reason = "";

    auto ok() const -> bool { return context.has_value(); }
  };

  static auto buildContext(const FastStaEnvironment& environment, const FastStaBuildInput& input, const FastStaContext* prepared_context = nullptr,
                           const FastStaContext* route_source_context = nullptr) -> BuildResult;
  static auto buildSharedClockOverlay(const FastStaEnvironment& environment, const Design& draft, const ClockLayout& layout, const SdcClockData& constraints,
                                      const FastStaContext* prepared_context = nullptr, const std::unordered_set<std::string>* dirty_nets = nullptr)
      -> BuildResult;
  static auto spliceClockContext(FastStaContext& context, FastStaContext overlay, const SdcClockData& constraints,
                                 const PreexistingClockEdits* source_edits = nullptr, const std::unordered_set<FastStaNetId>* signal_net_filter = nullptr)
      -> std::optional<std::string>;
  static auto projectSourceEdits(Wrapper& wrapper, const PreexistingClockEdits& edits, WrapperTimingGraph& graph) -> std::optional<std::string>;
  static auto needsResidentSourceEdits(const FastStaContext& context, const PreexistingClockEdits& edits) -> bool;
  static auto projectResidentClockBridges(FastStaContext& context, const FastStaContext& authority, const Design* committed_design,
                                          std::vector<FastStaNodeId>* out_owned_nodes = nullptr) -> void;
  static auto matchesClockInput(const FastStaContext& context, const FastStaBuildInput& input) -> bool;

 private:
  struct MatchingClockOverlay
  {
    FastStaContext context;
    std::vector<FastStaNodeId> source_node_ids;
    std::vector<FastStaNetId> source_net_ids;
  };

  static auto buildMatchingClockOverlay(const FastStaContext& context, const FastStaBuildInput& input) -> std::optional<MatchingClockOverlay>;
};

}  // namespace icts
