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
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace icts {

class Clock;
class ClockLayout;
class Design;
class Wrapper;
struct WrapperTimingGraph;
struct SdcClockData;
struct FastStaContext;
struct FastStaLibertyCell;
struct ClockWireTechnology;
class ClockWireOccupancyMap;

}  // namespace icts

namespace icts {

using FastStaContextId = std::size_t;
using FastStaNodeId = std::size_t;
using FastStaNetId = std::size_t;
using FastStaRcNodeId = std::size_t;

constexpr auto kInvalidFastStaContextId = std::numeric_limits<FastStaContextId>::max();
constexpr auto kInvalidFastStaNodeId = std::numeric_limits<FastStaNodeId>::max();
constexpr auto kInvalidFastStaNetId = std::numeric_limits<FastStaNetId>::max();
constexpr auto kInvalidFastStaRcNodeId = std::numeric_limits<FastStaRcNodeId>::max();

struct FastStaPoint
{
  int x_dbu = 0;
  int y_dbu = 0;
  auto operator==(const FastStaPoint&) const -> bool = default;
};

struct FastStaRcSegment
{
  FastStaPoint begin{};
  FastStaPoint end{};
  double resistance_ohm = 0.0;
  double capacitance_pf = 0.0;
  bool electrical_values_valid = false;
  auto operator==(const FastStaRcSegment&) const -> bool = default;
};

enum class FastStaTransition
{
  kRise,
  kFall
};

enum class FastStaTimingCheckKind
{
  kSetup,
  kHold
};

struct FastStaClockNetRouteGeometry
{
  std::string net_name = "";
  std::vector<FastStaRcSegment> routed_segments;
  auto operator==(const FastStaClockNetRouteGeometry&) const -> bool = default;
};

struct FastStaClockRouteGeometry
{
  int32_t design_dbu_per_um = 0;
  std::vector<FastStaClockNetRouteGeometry> clock_nets;
};

struct FastStaClockElectricalScope
{
  // Explicit CTS physical views select the owned clock overlay and actual load
  // pins. Graph-only views retain their SDC-resolved electrical scope.
  std::vector<FastStaNodeId> node_ids;
  std::vector<FastStaNetId> net_ids;
  // Retain externally constrained PAD load facts separately from in-chip CTS
  // nets. Direct cap/fanout queries still report their actual violations.
  std::vector<FastStaNetId> external_pad_boundary_net_ids;
  // Keep original declaration-only paths visible without certifying them as a
  // constructed clock tree. Full timing/power and direct DRV queries retain them.
  std::vector<FastStaNetId> declaration_only_net_ids;
};

enum class FastStaClockPointKind
{
  kSource,
  kBufferInput,
  kBufferOutput,
  kSink
};

enum class FastStaClockGraphTransition
{
  kRise,
  kFall
};

enum class FastStaClockGraphAnalysis
{
  kEarly,
  kLate
};

struct FastStaClockGraphTimingState
{
  FastStaClockGraphAnalysis analysis = FastStaClockGraphAnalysis::kLate;
  FastStaClockGraphTransition source_transition = FastStaClockGraphTransition::kRise;
  FastStaClockGraphTransition local_transition = FastStaClockGraphTransition::kRise;
  FastStaNodeId predecessor_node_id = kInvalidFastStaNodeId;
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  // Electrical worst slew for this analysis and pair of transitions.
  std::optional<double> worst_slew_ns = std::nullopt;
};

struct FastStaClockGraphNode
{
  FastStaNodeId id = kInvalidFastStaNodeId;
  std::string name = "";
  std::string instance_name = "";
  std::string pin_name = "";
  std::string cell_master = "";
  FastStaClockPointKind kind = FastStaClockPointKind::kSink;
  FastStaPoint location{};
  bool position_valid = false;
  bool sink = false;
  bool inactive = false;
  std::optional<double> arrival_ns = std::nullopt;
  std::optional<double> slew_ns = std::nullopt;
  std::vector<FastStaClockGraphTimingState> timing_states;
};

struct FastStaClockGraphEdge
{
  FastStaNodeId from_node_id = kInvalidFastStaNodeId;
  FastStaNodeId to_node_id = kInvalidFastStaNodeId;
  bool cell_arc = false;
  bool negative_unate = false;
  std::string net_name = "";
  std::string cell_master = "";
};

struct FastStaClockGraph
{
  std::string clock_name = "";
  std::string clock_net_name = "";
  std::vector<FastStaNodeId> root_node_ids;
  std::vector<FastStaClockGraphNode> nodes;
  std::vector<FastStaClockGraphEdge> edges;
  bool timing_available = false;
  std::string diagnostic = "";
};

enum class FastStaSlewRole
{
  kUnknown,
  kBufferInput,
  kSink
};

struct FastStaCapStatus
{
  FastStaNetId net_id = kInvalidFastStaNetId;
  std::string net_name = "";
  double load_cap_pf = 0.0;
  double max_cap_pf = 0.0;
  bool violated = false;
  bool constraint_available = false;
  bool limit_from_master = false;                               // Preserve the authority of a context/external bound across a master change.
  std::optional<double> coplanar_miller_cap_pf = std::nullopt;  // Spatial late load includes this increment over physical load.
  std::optional<double> driver_max_cap_pf = std::nullopt;
  bool driver_limit_forced = false;
};

struct FastStaFanoutStatus
{
  FastStaNetId net_id = kInvalidFastStaNetId;
  std::string net_name;
  // Physical load-pin count, including ignored IO, not Liberty fanout_load.
  std::size_t fanout = 0U;
  double max_fanout = 0.0;
  bool violated = false;
  bool constraint_available = false;
};
struct FastStaSlewStatus
{
  FastStaNodeId node_id = kInvalidFastStaNodeId;
  std::string node_name = "";
  FastStaSlewRole role = FastStaSlewRole::kUnknown;
  double slew_ns = 0.0;
  double max_slew_ns = 0.0;
  double clock_slew_budget_ns = 0.0;
  bool violated = false;
  bool constraint_available = false;
  bool limit_from_master = false;
  std::array<std::optional<double>, 2U> slew_by_edge_ns{};
  std::array<double, 2U> max_slew_by_edge_ns{0.0, 0.0};
  std::array<bool, 2U> limit_available_by_edge{};
};

struct FastStaSkewSummary
{
  bool valid = false;
  FastStaNodeId min_sink_node_id = kInvalidFastStaNodeId;
  FastStaNodeId max_sink_node_id = kInvalidFastStaNodeId;
  std::string min_sink_name = "";
  std::string max_sink_name = "";
  double min_arrival_ns = 0.0;
  double max_arrival_ns = 0.0;
  double skew_ns = 0.0;
};

struct FastStaPowerSummary
{
  // Clock-domain power only. Unknown gate controls use a toggling-clock proxy;
  // no data-net activity is fabricated from the clock frequency.
  double switching_power_w = 0.0;
  double internal_power_w = 0.0;
  double leakage_power_w = 0.0;
  double total_power_w = 0.0;
  double area_um2 = 0.0;
  std::size_t unknown_gate_activity_count = 0U;
};

struct FastStaTimingUncertainty
{
  double model_ns = 0.0;
  double rc_ns = 0.0;
  double numerical_ns = 0.0;

  [[nodiscard]] auto total_ns() const -> double { return model_ns + rc_ns + numerical_ns; }
};

struct FastStaTimingRelationFact
{
  std::string relation_id = "";
  std::string launch_pin_name = "";
  std::string capture_pin_name = "";
  FastStaNodeId launch_node_id = kInvalidFastStaNodeId;
  FastStaNodeId capture_node_id = kInvalidFastStaNodeId;
  FastStaNodeId launch_clock_node_id = kInvalidFastStaNodeId;
  FastStaNodeId capture_clock_node_id = kInvalidFastStaNodeId;
  FastStaTimingCheckKind check = FastStaTimingCheckKind::kSetup;
  FastStaTransition data_transition = FastStaTransition::kRise;
  FastStaTransition launch_clock_transition = FastStaTransition::kRise;
  FastStaTransition capture_clock_transition = FastStaTransition::kRise;
  double slack_ns = 0.0;
  FastStaTimingUncertainty uncertainty{};
  std::string launch_clock_name = "";
  std::string capture_clock_name = "";
  double arrival_ns = 0.0;
  double required_ns = 0.0;
  double requirement_ns = 0.0;
  bool clock_gating = false;
  bool output_delay = false;
};

enum class FastStaAnalysisKind
{
  kEarly,
  kLate
};

struct FastStaParasiticNodeFact
{
  std::string node_name = "";
  FastStaPoint location{};
  int routing_layer = -1;
  std::vector<std::string> terminal_pin_names;
  double capacitance_pf = 0.0;
  double wire_capacitance_pf = 0.0;
  double pin_capacitance_pf = 0.0;
};

struct FastStaParasiticEdgeFact
{
  std::size_t source_node_index = 0U;
  std::size_t target_node_index = 0U;
  double resistance_ohm = 0.0;
  double capacitance_pf = 0.0;
  double ground_capacitance_pf = 0.0;
  double coupling_capacitance_pf = 0.0;
};

struct FastStaParasiticNetFact
{
  std::string net_name = "";
  std::string driver_pin_name = "";
  std::vector<std::string> load_pin_names;
  std::vector<FastStaParasiticNodeFact> nodes;
  std::vector<FastStaParasiticEdgeFact> edges;
};

struct FastStaTimingSeedSet
{
  std::vector<std::size_t> relation_indexes;
};

struct FastStaEnvironment
{
  Wrapper* wrapper = nullptr;
  int32_t dbu_per_um = 0;
  int routing_layer = 0;
  std::optional<double> wire_width_um = std::nullopt;
  double root_input_slew_ns = 0.0;
  std::optional<double> max_cap_pf = std::nullopt;
  // A design-wide SDC capacitance limit, kept apart from `max_cap_pf` because it must be
  // honoured against the driver's Liberty rule instead of replacing it outright.
  std::optional<double> sdc_max_cap_pf = std::nullopt;
  // Positive configured clock-topology load-pin count, including source/shared
  // nets and ignored timing loads. Not Liberty-weighted SDC fanout_load.
  std::optional<std::size_t> max_fanout_count = std::nullopt;
  double max_buf_tran_ns = 0.0;
  double max_sink_tran_ns = 0.0;
  // The design-wide rule also governs logic pins. Clock budgets are resolved
  // by name and apply to the internal pins of the materialized clock tree.
  std::optional<double> sdc_max_transition_ns = std::nullopt;
  std::optional<std::map<std::string, double>> sdc_clock_transitions_ns = std::nullopt;
  // Design-wide fanout budget the logic summary is checked against. Zero means no
  // budget was established, so no violation can be reported.
  double max_fanout = 0.0;
  std::size_t worker_count = 4U;
  std::shared_ptr<const ClockWireTechnology> clock_wire_technology = nullptr;
  std::shared_ptr<const ClockWireOccupancyMap> clock_wire_occupancy = nullptr;
};

struct FastStaBuildInput
{
  const Clock* clock = nullptr;
  const FastStaClockRouteGeometry* route_geometry = nullptr;
  const WrapperTimingGraph* timing_graph = nullptr;
  const SdcClockData* constraints = nullptr;
  // Timing-only consumers do not fabricate missing Liberty power tables.
  bool require_power = true;
  // Borrowed only during construction; every context overlays all committed
  // clock topologies so the immutable input data graph cannot retain old CTS RC.
  const Design* committed_design = nullptr;
  const ClockLayout* committed_layout = nullptr;
  // Explicit CTS physical-clock view; graph-only callers default to SDC's
  // ideal/propagated declarations. This does not mutate the owned SDC snapshot.
  bool propagate_all_clocks = false;
};

struct FastStaBuildResult
{
  std::optional<FastStaContextId> context_id = std::nullopt;
  std::string failure_reason = "";

  auto ok() const -> bool { return context_id.has_value(); }
};

struct FastStaClockProposalBatch
{
  std::optional<FastStaContextId> shared_context_id = std::nullopt;
  std::vector<FastStaContextId> per_clock_context_ids;
  std::string failure_reason = "";

  auto ok() const -> bool { return shared_context_id.has_value() || !per_clock_context_ids.empty(); }
};

enum class FastStaTimingStatus
{
  kNotRun,
  kComplete,
  kInvalidInput,
  kUnsupported
};

struct FastStaTimingSummary
{
  FastStaTimingStatus status = FastStaTimingStatus::kNotRun;
  std::size_t node_count = 0U;
  std::size_t net_count = 0U;
  std::size_t relation_count = 0U;
  std::size_t endpoint_count = 0U;
  std::size_t launch_count = 0U;
  std::size_t setup_relation_count = 0U;
  std::size_t hold_relation_count = 0U;
  std::size_t logic_rc_node_count = 0U;
  std::size_t logic_rc_edge_count = 0U;
  std::size_t logic_pin_cap_count = 0U;
  std::size_t unsupported_count = 0U;
  std::size_t conditional_fallback_arc_count = 0U;
  std::size_t conditional_extrema_bundle_count = 0U;
  std::size_t skipped_launch_arc_count = 0U;
  std::size_t setup_violation_count = 0U;
  std::size_t hold_violation_count = 0U;
  std::size_t slew_violation_count = 0U;
  std::size_t cap_violation_count = 0U;
  std::size_t fanout_violation_count = 0U;
  std::optional<double> setup_min_slack_ns = std::nullopt;
  std::optional<double> hold_min_slack_ns = std::nullopt;
  double setup_wns_ns = 0.0;
  double setup_tns_ns = 0.0;
  double hold_wns_ns = 0.0;
  double hold_tns_ns = 0.0;
  double max_slew_ns = 0.0;
  double max_cap_pf = 0.0;
  double max_fanout = 0.0;
  double max_skew_ns = 0.0;
  double window_width_min_ns = 0.0;
  double window_width_median_ns = 0.0;
  double window_width_p95_ns = 0.0;
  double window_width_max_ns = 0.0;
  std::size_t window_conflict_count = 0U;
  double clock_propagation_runtime_s = 0.0;
  double logic_propagation_runtime_s = 0.0;
  double relation_extraction_runtime_s = 0.0;
  double runtime_s = 0.0;
  bool used_full_rebuild = false;
  std::size_t updated_clock_node_count = 0U;
  std::size_t updated_clock_net_count = 0U;
  std::size_t updated_logic_node_count = 0U;
  std::size_t visited_logic_node_count = 0U;
  std::string fallback_reason = "";
};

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
  auto resolveClockArcCell(FastStaContextId context_id, const std::string& inst_name, const std::string& cell_master, const std::string& input_port,
                           const std::string& output_port, FastStaLibertyCell& out) const -> bool;
  auto queryCapStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaCapStatus>;
  auto queryFanoutStatus(FastStaContextId context_id, FastStaNetId net_id) const -> std::optional<FastStaFanoutStatus>;
  auto querySlewStatus(FastStaContextId context_id, FastStaNodeId node_id) const -> std::optional<FastStaSlewStatus>;
  auto collectParasiticNetFacts(FastStaContextId context_id) const -> std::vector<FastStaParasiticNetFact>;

 private:
  struct ContextStore;

  auto buildContextImpl(const FastStaBuildInput& input, std::optional<FastStaContextId> prepared_context,
                        std::optional<FastStaContextId> constraint_source = std::nullopt) -> FastStaBuildResult;
  auto queryContext(FastStaContextId context_id) const -> const FastStaContext*;
  auto mutableContext(FastStaContextId context_id) -> FastStaContext*;

  std::unique_ptr<ContextStore> _contexts;
  std::optional<FastStaEnvironment> _environment = std::nullopt;
};

}  // namespace icts
