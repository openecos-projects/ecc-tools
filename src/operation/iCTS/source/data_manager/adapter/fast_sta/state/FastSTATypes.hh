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
 * @file FastSTATypes.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief Shared identifiers, inputs and results for CTS fast timing and power.
 */

#pragma once

#include <array>
#include <boost/container/flat_map.hpp>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "liberty_model/FastSTALibertyModel.hh"

namespace icts {

class Clock;
class ClockLayout;
class Design;
class Wrapper;
struct WrapperTimingGraph;
struct SdcClockData;
struct ClockWireTechnology;
class ClockWireOccupancyMap;

using FastStaContextId = std::size_t;
using FastStaNodeId = std::size_t;
using FastStaNetId = std::size_t;
using FastStaRcNodeId = std::size_t;

struct TimingContextPolicy
{
  bool require_power = true;
  bool optional_power = false;

  auto operator==(const TimingContextPolicy&) const -> bool = default;
};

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

enum class FastStaTimingCheckKind : std::uint8_t
{
  kSetup,
  kHold
};

enum class FastStaCrprMode : std::uint8_t
{
  kSamePin,
  kSameTransition,
  kDisabled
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

struct FastStaGateResizeTarget
{
  std::string clock_pin;
  std::string output_pin;
  std::vector<std::string> control_pins;
  std::optional<bool> combinational_active_clock_level;
  std::optional<bool> combinational_active_control_level;
  std::vector<std::string> changed_instances;
};

struct FastStaGateResizeMeasurements
{
  struct RelationKey
  {
    FastStaNodeId launch_node_id = kInvalidFastStaNodeId;
    FastStaNodeId capture_node_id = kInvalidFastStaNodeId;
    FastStaNodeId launch_clock_node_id = kInvalidFastStaNodeId;
    FastStaNodeId capture_clock_node_id = kInvalidFastStaNodeId;
    FastStaTimingCheckKind check = FastStaTimingCheckKind::kSetup;
    FastStaTransition data_transition = FastStaTransition::kRise;
    FastStaTransition launch_clock_transition = FastStaTransition::kRise;
    FastStaTransition capture_clock_transition = FastStaTransition::kRise;
    FastStaTransition reference_transition = FastStaTransition::kRise;
    bool clock_gating = false;
    bool asynchronous = false;
    bool output_delay = false;
    std::uint64_t identity_hash = 0;
    auto operator==(const RelationKey&) const -> bool = default;
    auto operator<=>(const RelationKey&) const = default;
  };
  std::map<std::string, double> arrival_ns;
  std::map<std::string, double> electrical_excess;
  std::map<std::string, double> pulse_margin_ns;
  struct Relation
  {
    double slack_ns;
    double directed_skew_ns;
    bool hold;
    auto operator==(const Relation&) const -> bool = default;
  };
  boost::container::flat_map<RelationKey, Relation> relations;
  // Keep the gate's own hold relations available for final certification.
  std::map<std::string, double> hold_slack_ns;
  // A bypass only edits the synthesized overlay. Resident pin indexes keep
  // their identity across the incumbent and trial in the same transaction.
  struct SkewWitness
  {
    FastStaNodeId launch;
    FastStaNodeId capture;
    std::string launch_clock;
    std::string capture_clock;
    FastStaTransition launch_edge;
    FastStaTransition capture_edge;
    FastStaTransition reference_edge;
    bool setup;
    double allowed_ns;
    auto operator==(const SkewWitness&) const -> bool = default;
  };
  std::vector<SkewWitness> bypass_skew_witnesses;
  double gate_load_cap_excess_pf = 0.0;
  auto operator==(const FastStaGateResizeMeasurements&) const -> bool = default;
};

struct FastStaClockGateLocalMargins
{
  double setup_slack_ns = 0.0;
  double hold_slack_ns = 0.0;
  double pulse_margin_ns = 0.0;
  double slew_margin_ns = 0.0;
  double cap_margin_pf = 0.0;
  bool setup_available = false;
  bool hold_available = false;
  bool pulse_available = false;
  bool slew_available = false;
  bool cap_available = false;

  [[nodiscard]] auto available() const -> bool { return setup_available && hold_available && pulse_available && slew_available && cap_available; }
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
  FastStaTransition reference_transition = FastStaTransition::kRise;
  bool asynchronous = false;
  bool output_delay = false;
  double adverse_clock_skew_ns = 0.0;
  double crpr_ns = 0.0;
};

// For setup the late end is the launching clock, for hold it is the capturing
// clock. The source transitions include the resolved clock path polarity.
enum class FastStaLaunchRole : std::uint8_t
{
  kRegister,
  kClockData,
  kPort
};
struct FastStaClockPathLimit
{
  std::size_t late_pin{};
  std::size_t early_pin{};
  FastStaTransition late_edge;
  FastStaTransition early_edge;
  double slack_at_zero_skew_ns{};
  FastStaTimingCheckKind kind = FastStaTimingCheckKind::kSetup;
  FastStaLaunchRole role = FastStaLaunchRole::kRegister;
  bool gate_check = false;
  bool asynchronous = false;
};
static_assert(sizeof(FastStaClockPathLimit) == 40U);

struct CompactLaunchMerge
{
  static constexpr std::uint32_t kMerge = 1U << 31U;
  std::uint32_t left_ref;
  std::uint32_t right_ref;
  double left_offset_ns;
  double right_offset_ns;
};
static_assert(sizeof(CompactLaunchMerge) == 24U);

struct FastStaWindowCheck
{
  std::uint32_t launch_ref{};
  std::uint32_t capture{};
  double offset_ns{};
  FastStaTimingCheckKind kind;
  FastStaTransition launch_edge;
  FastStaTransition capture_edge;
  bool output_delay{};
  FastStaLaunchRole role = FastStaLaunchRole::kRegister;
  bool gate_check = false;
  bool asynchronous = false;
};
static_assert(sizeof(FastStaWindowCheck) == 24U);

struct FastStaClockPathLimits
{
  std::vector<std::string> pins;
  std::vector<FastStaClockPathLimit> checks;
  std::vector<FastStaWindowCheck> windows;
  std::vector<CompactLaunchMerge> window_merges;
};

struct FastStaContext;
namespace fast_sta {
struct LogicAnalysis;
}

struct FastStaGateBatch
{
  enum class Phase
  {
    kInput,
    kReference,
    kTrial,
    kFinal
  };
  using Group = std::tuple<std::string, std::string, FastStaLaunchRole, FastStaTimingCheckKind, bool, bool, bool, std::size_t>;
  struct Summary
  {
    double worst = 0, sum = 0, endpoints = 0, minimum = 0;
    void add(double slack);
    void flush();
    auto preserves(const Summary& floor) const -> bool;
  };
  struct Witness
  {
    std::uint32_t ep = UINT32_MAX, launch = UINT32_MAX, capture = UINT32_MAX;
  };
  struct Page
  {
    std::vector<std::uint64_t> keys;
    std::map<std::size_t, std::array<double, 2>> negatives;
    std::size_t cursor = 0;
  };
  struct State
  {
    std::size_t id = 0;
    std::map<unsigned, Page> pages;
    std::array<Summary, 2> original{}, retained{}, trial{};
    double bare = std::numeric_limits<double>::infinity();
    double worst = std::numeric_limits<double>::infinity();
    double delta = 0;
    std::vector<Witness> losses;
    Witness worst_event;
    const Group* key = nullptr;
    const char* status = "sync";
  };
  struct Event
  {
    State* state;
    std::uint32_t ck;
    unsigned edges;
    double raw, corrected;
    std::uint32_t launch;
  };
  using Controls = bool (*)(const FastStaContext&, const fast_sta::LogicAnalysis&, std::vector<FastStaTimingRelationFact>&);
  Controls controls = nullptr;
  std::size_t node_count = 0;
  std::map<Group, State> groups;
  std::vector<Event> events;
  std::vector<std::pair<std::uint64_t*, unsigned>> recovered;
  std::map<std::string, double> holds;
  Phase phase = Phase::kInput;
  std::uint32_t endpoint = UINT32_MAX;
  std::size_t count = 0;
  std::uint32_t failed = UINT32_MAX;
  std::string failed_pin, reason, failed_group;
  std::vector<Witness> failures;
  std::vector<std::string> failed_clock_pins;
  Group rejected{};
  unsigned rejected_side = 0;
  void reject(const char* why, const Group& group, Witness event, unsigned side = 0);
  bool valid = true;
  void begin(Phase next, std::size_t nodes);
  void observe(const Group& group, std::uint32_t ep, std::uint32_t ck, unsigned edges, double raw, double corrected, double zero, double delta,
               const char* status, std::uint32_t launch = UINT32_MAX);
  void flush();
  auto finish() -> bool;
};

struct FastStaClockPathCapture
{
  std::string_view clock_name;
  FastStaClockPathLimits limits;
  FastStaGateBatch* batch = nullptr;
  bool retain_gate_timing = false;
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
  // The configured clock stack is passed to the physical query so the
  // layered and affine paths use the same layer authority.
  std::vector<unsigned> clock_layers;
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
  bool read_live_timing_graph = false;
  // The synthesis input needs clock timing and power. Its logic timing is
  // evaluated on the first legalized clock tree.
  bool defer_logic_timing = false;
  bool use_design_clock_order = false;
  bool collect_clock_scopes = false;
  // A caller that owns the input snapshot can release it after the final import.
  std::function<void()> release_timing_graph = {};
  // Gate-resize trials retain rollback state for the whole logic publication.
  bool compact_trial_timing = false;
  const FastStaGateResizeMeasurements* gate_trial_baseline = nullptr;
  bool gate_bypass_trial = false;
  // When require_power is false, still attempt power analysis when available
  // without failing timing-only contexts on incomplete or mixed-supply power data.
  bool optional_power = false;
  // Optional signal-net subset for deferred cone timing. When provided, only
  // these resident logic nets are refreshed and reduced with the clock view.
  const std::unordered_set<FastStaNetId>* deferred_signal_net_filter = nullptr;
};

struct FastStaBuildResult
{
  std::optional<FastStaContextId> context_id = std::nullopt;
  std::string failure_reason = "";
  std::string diagnostic_code;
  std::string diagnostic_message;

  auto ok() const -> bool { return context_id.has_value(); }
};

struct FastStaClockProposalBatch
{
  std::optional<FastStaContextId> shared_context_id = std::nullopt;
  std::vector<FastStaContextId> clock_context_ids;
  std::string failure_reason = "";

  std::vector<bool> updated_scopes = {};

  auto ok() const -> bool { return shared_context_id.has_value() || !clock_context_ids.empty(); }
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
  std::string diagnostic_code;
  std::string diagnostic_message;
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

}  // namespace icts
