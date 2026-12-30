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
 * @file FastSTAContextStore.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Private context ownership and reversible timing edit records.
 */

#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTATypes.hh"
#include "constraints/TimingConstraints.hh"
#include "timing/FastSTALogicAnalysis.hh"

namespace icts {
struct FastStaDirtyRegion;
}

namespace icts {

struct FastStaContextStore
{
  struct LogicTimingState
  {
    FastStaNodeId id;
    FastStaClockMatrix<std::array<FastStaTimingPoint, 1U>> scalar;
    FastStaClockMatrix<FastStaTimingEdges> early;
    FastStaClockMatrix<FastStaTimingEdges> late;
    struct LogicEdges
    {
      FastStaTimingEdges early;
      FastStaTimingEdges late;
    };
    std::unique_ptr<LogicEdges> logic_edges;
    FastStaClockSlewStates<FastStaClockWorstWaveform> clock_worst_slew;
    FastStaLogicTags tagged_early;
    FastStaLogicTags tagged_late;

    LogicTimingState(FastStaNodeId node_id, FastStaContext& context, bool preserve_logic);

    void swap(FastStaContext& context);
  };

  struct NodePrepState
  {
    struct PinFacts
    {
      std::string clock_name;
      std::string clock_from_port;
      std::string clock_to_port;
      std::optional<FastStaPinCaps> caps;
    };
    std::unique_ptr<PinFacts> pin_facts;
    FastStaNodeId id;
    double input_cap;
    FastStaNodeKind kind;
    FastStaNodeDomain domain;
    std::optional<bool> case_value;
    bool clock_inactive;
    bool clock_edge_triggered;
    FastStaTransition clock_trigger_transition;
    bool cap_available;

    NodePrepState(FastStaNodeId node_id, const FastStaNode& node);
    auto matches(const FastStaNode& node) const -> bool;

    void swap(FastStaContext& context);
  };

  struct ClockTopologyState
  {
    std::vector<FastStaNode> node_suffix;
    std::vector<FastStaNet> net_suffix;
    std::vector<NodePrepState> preparation;
    std::unordered_map<FastStaNodeId, FastStaContext::InitialNodeState> initial_clock_nodes;
    std::unordered_map<FastStaNetId, FastStaNetDomain> initial_clock_nets;
    bool clock_domain_initialized;
    std::unordered_map<std::string, FastStaNodeId> initial_inputs;
    std::unordered_map<std::string, FastStaNodeId> initial_outputs;
    std::unordered_map<std::string, FastStaNodeId> inputs;
    std::unordered_map<std::string, FastStaNodeId> outputs;
    std::unordered_map<FastStaNodeId, std::vector<FastStaClockCellArc>> clock_cell_inputs;
    std::unordered_map<FastStaNodeId, FastStaClockOutputIds> clock_cell_outputs;
    std::unordered_map<std::string, bool> case_values;
    std::unordered_map<FastStaNodeId, std::array<std::array<double, 2U>, 2U>> io_caps;
    std::unordered_map<std::string, FastStaLibertyCell> clock_receiver_liberty_by_master;
    SdcClockData constraints;
    std::vector<FastStaNodeId> clock_sources;
    std::vector<FastStaNodeId> owned_nodes;
    std::vector<FastStaNodeId> owned_sinks;
    std::vector<FastStaNodeId> overlay_nodes;
    std::vector<FastStaNetId> overlay_nets;
    std::vector<FastStaClockRouteGeometry> routes;
    std::shared_ptr<const FastStaLogicPreparation> logic_preparation;
    FastStaNodeId source;
    std::string clock_name;
    std::string clock_net_name;
    double period;
    bool owner_scope;
    bool has_resident_owned_clock_nodes;
    bool has_reconvergent_clock_cells;
    std::shared_ptr<const FastStaClockOverlayMembership> clock_overlay_membership;
    std::vector<FastStaClockScope> clock_scopes;
    std::optional<std::size_t> active_clock_scope_index;
    std::unordered_map<FastStaNodeId, std::vector<std::string>> clock_tags_by_node;
    std::unordered_map<FastStaNodeId, std::array<double, 2U>> endpoint_insertion_delay_ns;

    explicit ClockTopologyState(const FastStaContext& context);
    void pruneUnchangedPreparation(const FastStaContext& context);

    void swap(FastStaContext& context);
  };

  struct TimingEditState
  {
    std::vector<std::pair<FastStaNodeId, FastStaNode>> nodes;
    std::vector<std::pair<FastStaNetId, FastStaNet>> nets;
    std::vector<std::pair<std::size_t, FastStaTimingArc>> arcs;
    std::vector<LogicTimingState> logic;
    std::vector<std::pair<FastStaNodeId, std::array<double, 3U>>> additional_node_power;
    std::vector<std::pair<FastStaNetId, double>> additional_net_power;
    std::vector<FastStaTimingRelationFact> relations;
    std::vector<FastStaStoredCheck> stored_checks;
    FastStaTimingSeedSet seeds;
    FastStaSkewSummary skew;
    FastStaTimingSummary summary;
    FastStaPowerSummary power;
    std::unique_ptr<FastStaContext> cold_state;
    std::unique_ptr<ClockTopologyState> topology;
    std::optional<std::vector<std::shared_ptr<const void>>> signal_rc_storage;
    struct LogicPublication
    {
      LogicTimingBuffers timing;
      std::shared_ptr<const fast_sta::LogicAnalysis> compact_timing;
      std::unordered_map<FastStaNodeId, FastStaNodeLogicTags> tags;
    };
    std::optional<LogicPublication> logic_publication;
    bool complete = false;
    bool timing_valid = false;
    bool power_valid = false;
    bool logic_tags_valid = false;
    bool clock_timing_valid = false;

    TimingEditState(FastStaContext& context, const FastStaDirtyRegion* region = nullptr, bool preserve_power = false, bool preserve_compact_logic = false);

    // Swapping is an exact inverse, including published tags/relations and
    // electrical reductions. No propagation or library access occurs here.
    void swap(FastStaContext& context);
  };

  struct ContextTransaction
  {
    FastStaContextId committed_id;
    FastStaContextId pending_id;
    bool pending_active = true;
    std::vector<TimingEditState> edits;
    std::unique_ptr<fast_sta::PendingLogicPublication> deferred_logic;
    std::optional<FastStaContextId> shared_logic_source;

    void activate(FastStaContext& context, bool pending);
  };

  std::shared_ptr<FastStaDriverResponseMemo> driver_response_memo;
  std::vector<std::shared_ptr<FastStaContext>> contexts;
  std::vector<bool> context_valid;
  struct ClockScopeHandle
  {
    FastStaContextId owner;
    std::size_t scope;
  };
  std::unordered_map<FastStaContextId, ClockScopeHandle> clock_scope_handles;
  std::unordered_map<FastStaContextId, std::size_t> primary_scope_indices;
  std::unordered_map<FastStaContextId, ContextTransaction> transactions;
  std::unordered_map<FastStaContextId, FastStaContextId> pending_by_committed;
};

}  // namespace icts
