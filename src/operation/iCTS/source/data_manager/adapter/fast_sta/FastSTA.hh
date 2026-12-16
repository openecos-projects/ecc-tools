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
 * @file FastSTA.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief CTS-facing facade for fast timing and power calculation.
 */

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "state/FastSTATypes.hh"

namespace icts {

struct FastStaContext;
struct FastStaContextStore;

class FastSTA
{
 public:
  FastSTA();
  ~FastSTA();

  FastSTA(const FastSTA& rhs) = delete;
  FastSTA(FastSTA&& rhs) = delete;
  auto operator=(const FastSTA& rhs) -> FastSTA& = delete;
  auto operator=(FastSTA&& rhs) -> FastSTA& = delete;

  auto bindEnvironment(const FastStaEnvironment& environment) -> void;
  auto buildContext(const FastStaBuildInput& input, std::optional<FastStaContextId> prepared_context = std::nullopt) -> FastStaBuildResult;
  // Price an unpublished physical clock view against the same validated SDC
  // authority. Off-view declarations/case facts remain owned by the complete
  // source; this view is never sufficient for a complete-context publication.
  auto buildClockProposalContext(FastStaContextId source_context_id, const FastStaBuildInput& input,
                                 std::optional<FastStaContextId> prepared_context = std::nullopt) -> FastStaBuildResult;
  auto buildClockProposalBatch(std::span<const FastStaContextId> source_context_ids, const Design& draft, const ClockLayout& layout,
                               const SdcClockData& constraints, std::optional<FastStaContextId> prepared_context = std::nullopt, bool require_power = false)
      -> FastStaClockProposalBatch;
  auto selectClockScope(FastStaContextId context_id, std::size_t scope_index) -> bool;
  auto synchronizeClockContext(FastStaContextId pending_id, const FastStaBuildInput& input) -> FastStaBuildResult;
  auto beginContextTransaction(FastStaContextId context_id) -> FastStaBuildResult;
  auto commitContextTransaction(FastStaContextId pending_id) -> bool;
  auto commitContextTransactions(std::span<const FastStaContextId> pending_ids) -> bool;
  auto discardContextTransaction(FastStaContextId pending_id) -> bool;
  static auto collectClockRouteGeometry(const ClockLayout& layout, std::size_t clock_index) -> FastStaClockRouteGeometry;
  auto eraseContext(FastStaContextId context_id) -> bool;
  auto reset() -> void;

  auto queryClockElectricalScope(FastStaContextId context_id) const -> std::optional<FastStaClockElectricalScope>;
  // Owned clock topology and committed early/late timing states. The graph is
  // a value snapshot: callers may retain it after the context is erased.
  auto collectClockGraph(FastStaContextId context_id) const -> std::optional<FastStaClockGraph>;
  auto collectClockPathLimits(FastStaContextId context_id) const -> std::optional<FastStaClockPathLimits>;
  auto resolveClockArcCell(FastStaContextId context_id, const std::string& inst_name, const std::string& cell_master, const std::string& input_port,
                           const std::string& output_port, FastStaLibertyCell& out) const -> bool;
  auto queryCapStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaCapStatus>;
  auto queryFanoutStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaFanoutStatus>;
  auto querySlewStatus(FastStaContextId context_id, FastStaNodeId node_id) const -> std::optional<FastStaSlewStatus>;
  auto collectParasiticNetFacts(FastStaContextId context_id) const -> std::vector<FastStaParasiticNetFact>;

 private:
  friend struct FastSTAClockGraphTestAccess;

  auto buildContextImpl(const FastStaBuildInput& input, std::optional<FastStaContextId> prepared_context,
                        std::optional<FastStaContextId> constraint_source = std::nullopt) -> FastStaBuildResult;
  auto queryContext(FastStaContextId context_id) const -> const FastStaContext*;
  auto mutableContext(FastStaContextId context_id) -> FastStaContext*;

  std::unique_ptr<FastStaContextStore> _contexts;
  std::optional<FastStaEnvironment> _environment = std::nullopt;
};

}  // namespace icts
