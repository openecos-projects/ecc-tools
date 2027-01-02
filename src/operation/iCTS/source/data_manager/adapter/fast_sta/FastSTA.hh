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

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../../FastStaTimingPolicy.hh"
#include "state/FastSTATypes.hh"

namespace idb {
class IdbNet;
class IdbPin;
}  // namespace idb

namespace icts {

struct FastStaContext;
struct FastStaContextStore;
struct FastStaNode;
struct FastStaClockScope;
struct FastStaDirtyRegion;
struct FastStaHoldCoiCertificate;
struct PreexistingClockEdits;

struct FastStaClockSlewLimit
{
  std::array<double, 2U> edges{};
  bool available = false;
  bool violated = false;
};

struct FastStaClockPinTiming
{
  const FastStaNode* node = nullptr;
  bool sink = false;

  [[nodiscard]] auto active() const -> bool;
  [[nodiscard]] auto name() const -> std::string;
  auto visitStates(const std::function<void(const FastStaClockGraphTimingState&)>& visit) const -> void;
};

// Borrows the clock scope from one context. The view and its pins are valid
// until the next mutation of that context.
class FastStaClockTimingView
{
 public:
  explicit FastStaClockTimingView(const FastStaContext& context);
  explicit FastStaClockTimingView(std::shared_ptr<const FastStaContext> context);
  [[nodiscard]] auto find(const std::string& name) const -> FastStaClockPinTiming;
  [[nodiscard]] auto nodeId(const std::string& name) const -> FastStaNodeId;
  [[nodiscard]] auto netId(const std::string& name) const -> FastStaNetId;
  auto visitSinks(const std::function<void(FastStaClockPinTiming)>& visit) const -> void;

 private:
  [[nodiscard]] auto isOwned(FastStaNodeId id) const -> bool;
  [[nodiscard]] auto isSink(FastStaNodeId id) const -> bool;

  std::shared_ptr<const FastStaContext> _owner;
  const FastStaContext* _context;
  const FastStaClockScope* _scope;
  std::vector<bool> _indexed_nodes;
  std::vector<bool> _owned_nodes;
  std::vector<bool> _owned_sinks;
};
class ScopedFastStaContext;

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
                               const SdcClockData& constraints, std::optional<FastStaContextId> prepared_context = std::nullopt, bool require_power = false,
                               const std::unordered_set<std::string>* dirty_nets = nullptr) -> FastStaClockProposalBatch;
  void retainClockProposalRoutes(FastStaContextId context_id);
  void compactClockProposalTiming(FastStaContextId context_id);
  auto extractClockProposalRoutes(FastStaContextId context_id, const Design& draft, const ClockLayout& layout) -> std::size_t;
  auto selectClockScope(FastStaContextId context_id, std::size_t scope_index) -> bool;
  auto synchronizeClockContext(FastStaContextId pending_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context = std::nullopt)
      -> FastStaBuildResult;
  auto captureClockPathLimits(FastStaContextId committed_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context,
                              FastStaClockPathLimits& limits, ScopedFastStaContext* captured_routes = nullptr) -> FastStaBuildResult;
  auto captureAllClockPathLimits(FastStaContextId committed_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context,
                                 std::span<FastStaClockPathCapture> captures, ScopedFastStaContext* captured_routes = nullptr,
                                 ScopedFastStaContext* captured_timing = nullptr) -> FastStaBuildResult;
  auto beginContextTransaction(FastStaContextId context_id) -> FastStaBuildResult;
  auto commitContextTransaction(FastStaContextId pending_id) -> bool;
  auto commitContextTransactions(std::span<const FastStaContextId> pending_ids) -> bool;
  auto discardContextTransaction(FastStaContextId pending_id) -> bool;
  auto rollbackClockContextUpdate(FastStaContextId pending_id) -> bool;
  static auto collectClockRouteGeometry(const ClockLayout& layout, std::size_t clock_index) -> FastStaClockRouteGeometry;
  auto eraseContext(FastStaContextId context_id) -> bool;
  auto reset() -> void;

  auto clockGateResizeCanImprove(FastStaContextId context_id, const FastStaGateResizeTarget& target, const std::string& master) const -> bool;
  auto clockGateResizeResponse(FastStaContextId context_id, const FastStaGateResizeTarget& target, const std::string& master) const
      -> std::optional<std::array<double, 3U>>;
  auto measureClockGateResize(FastStaContextId context_id, const FastStaGateResizeTarget& target,
                              std::optional<double> bypass_skew_bound_ns = std::nullopt) const -> std::optional<FastStaGateResizeMeasurements>;
  auto evaluateHoldCoi(FastStaContextId source, const FastStaGateResizeTarget& target, const SdcClockData& constraints, const Design& design,
                       const ClockLayout& layout, std::optional<FastStaContextId> reusable_routes = std::nullopt)
      -> std::optional<FastStaGateResizeMeasurements>;
  // Drop memoized load responses while retaining the immutable timing graph.
  auto releaseDriverResponseLoadResponses() -> void;
  auto collectHoldCoi(FastStaContextId context_id, std::span<const FastStaGateResizeTarget> targets, std::span<const std::string> required_relations = {}) const
      -> FastStaHoldCoiCertificate;
  auto contextRequiresPower(FastStaContextId context_id) const -> bool;
  auto contextTimingPolicy(FastStaContextId context_id) const -> std::optional<TimingContextPolicy>;
  auto measureClockGateLocalMargins(FastStaContextId context_id, const FastStaGateResizeTarget& target) const -> FastStaClockGateLocalMargins;
  auto applyLocalElectricalMargins(FastStaContextId context_id, const FastStaGateResizeTarget& target, FastStaClockGateLocalMargins& result) const -> void;
  [[nodiscard]] auto hasCombinationalClockGateTiming(FastStaContextId context_id, const FastStaGateResizeTarget& target) const -> bool;
  auto queryClockElectricalScope(FastStaContextId context_id) const -> std::optional<FastStaClockElectricalScope>;
  // Owned clock topology and committed early/late timing states. The graph is
  // a value snapshot: callers may retain it after the context is erased.
  auto collectClockGraph(FastStaContextId context_id, bool include_topology = true) const -> std::optional<FastStaClockGraph>;
  auto clockTimingView(FastStaContextId context_id) const -> std::optional<FastStaClockTimingView>;
  // Optional endpoint sets only gate deferred analysis. A positive query
  // returns limits for the whole clock, never a subset of its checks.
  auto collectClockPathLimits(FastStaContextId context_id, std::span<const FastStaClockGraphNode* const> late = {},
                              std::span<const FastStaClockGraphNode* const> early = {}) const -> std::optional<FastStaClockPathLimits>;
  // Capture only clocks belonging to the same deferred, immutable input graph.
  auto collectSharedClockPathLimits(std::span<const FastStaContextId> contexts, std::span<FastStaClockPathCapture> captures) const -> bool;
  auto resolveClockArcCell(FastStaContextId context_id, const std::string& inst_name, const std::string& cell_master, const std::string& input_port,
                           const std::string& output_port, FastStaLibertyCell& out) const -> bool;
  // The cell that carries another clock into this clock root, such as a divider flop.
  auto resolveClockRootCell(FastStaContextId context_id, const std::string& output_pin) const -> std::optional<FastStaClockRootCell>;
  auto queryCapStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaCapStatus>;
  auto queryCapStatus(FastStaContextId context_id, std::string_view net_name) const -> std::optional<FastStaCapStatus>;
  auto queryFanoutStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaFanoutStatus>;
  auto querySlewStatus(FastStaContextId context_id, FastStaNodeId node_id) const -> std::optional<FastStaSlewStatus>;
  auto querySlewStatus(FastStaContextId context_id, std::string_view pin_name) const -> std::optional<FastStaSlewStatus>;
  auto collectSlewStatuses(FastStaContextId context_id, std::span<const FastStaNodeId> nodes) const -> std::optional<std::vector<FastStaSlewStatus>>;
  auto collectClockSlewLimits(FastStaContextId context_id, std::span<const FastStaNodeId> nodes) const -> std::optional<std::vector<FastStaClockSlewLimit>>;
  auto collectParasiticNetFacts(FastStaContextId context_id) const -> std::vector<FastStaParasiticNetFact>;
  auto retainLiveIdbObjects(std::span<const idb::IdbPin* const> retiring_pins, std::span<const idb::IdbNet* const> retiring_nets) -> void;

  auto setEndpointInsertionDelay(FastStaContextId context_id, FastStaNodeId node_id, double early_ns, double late_ns) -> bool;

 private:
  friend class DataManager;
  friend struct FastSTAClockGraphTestAccess;
  friend struct FastSTAAudit19TestAccess;

  auto buildContextImpl(const FastStaBuildInput& input, std::optional<FastStaContextId> prepared_context,
                        std::optional<FastStaContextId> constraint_source = std::nullopt, const FastStaContext* live_graph_source = nullptr)
      -> FastStaBuildResult;
  auto synchronizeClockContextImpl(FastStaContextId pending_id, const FastStaBuildInput& input, std::optional<FastStaContextId> route_source_context,
                                   std::span<FastStaClockPathCapture> inspect_paths, bool defer_logic_until_commit = false,
                                   std::unique_ptr<FastStaContext>* captured_routes = nullptr, ScopedFastStaContext* last_route_owner = nullptr,
                                   std::optional<FastStaContextId> shared_logic_source = std::nullopt) -> FastStaBuildResult;
  struct ClockContextBuildOptions
  {
    std::optional<FastStaContextId> route_source_context;
    std::span<FastStaClockPathCapture> inspect_paths;
    bool defer_logic_until_commit = false;
    std::unique_ptr<FastStaContext>* captured_routes = nullptr;
    ScopedFastStaContext* last_route_owner = nullptr;
    std::optional<FastStaContextId> shared_logic_source;
  };
  auto synchronizeClockContextBuild(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input,
                                    const ClockContextBuildOptions& options) -> FastStaBuildResult;
  auto synchronizeClockContextBuildNormalized(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input,
                                              std::span<FastStaClockPathCapture> inspect_paths, std::optional<FastStaContext>& build_context,
                                              std::optional<FastStaBuildResult>& result) -> bool;
  struct ClockContextFinishState;
  auto finishClockContextBuild(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input, const ClockContextFinishState& state)
      -> FastStaBuildResult;
  auto prepareClockContextBuild(FastStaContextId pending_id, FastStaContext& context, const FastStaBuildInput& input,
                                std::optional<FastStaContextId> route_source_context, std::unique_ptr<FastStaContext>* captured_routes,
                                ScopedFastStaContext* last_route_owner, std::optional<FastStaContext>& build_context) -> std::optional<FastStaBuildResult>;
  static auto collectClockContextBuildInputs(FastStaContext& context, const FastStaContext& built, const FastStaBuildInput& input, std::vector<bool>& nodes,
                                             std::unordered_set<FastStaNetId>& nets, std::unordered_set<FastStaNetId>& edited_signal_nets) -> bool;
  static auto rejectClockTrial(const FastStaContext& context, const FastStaBuildInput& input, std::span<const FastStaClockPathCapture> inspect_paths,
                               const FastStaDirtyRegion& region, const PreexistingClockEdits* source_edits, bool& bypass_skew_rejected) -> bool;
  static auto collectGateControls(const FastStaContext& context, const fast_sta::LogicAnalysis& result, std::vector<FastStaTimingRelationFact>& composed)
      -> bool;
  static auto validateReceipts(const FastStaContext& context, const Design& design) -> bool;
  static auto gateBypassFailsSkewChecks(const FastStaContext& context, std::span<const FastStaGateResizeMeasurements::SkewWitness> witnesses) -> bool;
  static auto gateTrialFailsPulseChecks(const FastStaContext& context, std::span<const FastStaNodeId> clock_nodes,
                                        const FastStaGateResizeMeasurements& baseline, std::span<const std::string> resized_instances) -> bool;
  auto makeClockScopeHandle(FastStaContextId owner, std::size_t scope) -> FastStaContextId;
  auto prepareClockScopes(FastStaContextId owner, bool include_declarations) -> bool;
  auto queryContext(FastStaContextId context_id, std::optional<std::size_t> scope = std::nullopt) const -> const FastStaContext*;
  auto queryContextShared(FastStaContextId context_id, std::optional<std::size_t> scope = std::nullopt) const -> std::shared_ptr<const FastStaContext>;
  auto mutableContext(FastStaContextId context_id) -> FastStaContext*;

  std::unique_ptr<FastStaContextStore> _contexts;
  std::optional<FastStaEnvironment> _environment = std::nullopt;
  mutable std::recursive_mutex _context_query_mutex;
};

class ScopedFastStaContext
{
 public:
  ScopedFastStaContext() = default;
  ScopedFastStaContext(FastSTA* sta, FastStaContextId context_id) : _sta(sta), _id(context_id) {}
  ScopedFastStaContext(const ScopedFastStaContext&) = delete;
  auto operator=(const ScopedFastStaContext&) -> ScopedFastStaContext& = delete;

  ScopedFastStaContext(ScopedFastStaContext&& other) noexcept : _sta(other._sta), _id(other._id)
  {
    other._sta = nullptr;
    other._id.reset();
  }

  auto operator=(ScopedFastStaContext&& other) noexcept -> ScopedFastStaContext&
  {
    if (this != &other) {
      reset();
      _sta = other._sta;
      _id = other._id;
      other._sta = nullptr;
      other._id.reset();
    }
    return *this;
  }

  ~ScopedFastStaContext() { reset(); }

  [[nodiscard]] auto id() const -> std::optional<FastStaContextId> { return _id; }

  auto release() -> std::optional<FastStaContextId>
  {
    _sta = nullptr;
    return std::exchange(_id, std::nullopt);
  }

  auto reset() -> void
  {
    if (_sta != nullptr && _id.has_value()) {
      (void) _sta->eraseContext(*_id);
    }
    _sta = nullptr;
    _id.reset();
  }

 private:
  FastSTA* _sta = nullptr;
  std::optional<FastStaContextId> _id = std::nullopt;
};

}  // namespace icts
