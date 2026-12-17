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
 * @file FastSTAClockState.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief CTS fast STA resident graph state.
 */

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "clock_net_parasitic/FastSTAClockNetParasitic.hh"
#include "liberty/FastSTALibertyModel.hh"
#include "timing/FastSTAClockTiming.hh"
#include "timing/TimingConstraints.hh"

namespace idb {
class IdbNet;
class IdbPin;
}  // namespace idb

namespace icts {

enum class FastStaNodeKind : std::uint8_t
{
  kSource,
  kBufferInput,
  kBufferOutput,
  kSink
};

enum class FastStaNodeDomain : std::uint8_t
{
  kClock,
  kLogic
};

enum class FastStaNetDomain : std::uint8_t
{
  kClock,
  kLogic
};

struct FastStaNode
{
  FastStaOutputNets output_net_ids;
  const idb::IdbPin* source_pin = nullptr;
  const FastStaPinModel* source_model = nullptr;

 private:
  FastStaNodeSideRef _side;

 public:
  FastStaPoint location{};
  FastStaIncomingNet incoming_net_id;

  FastStaOptionalOrientation physical_orientation;
  FastStaOptionalBool case_value;
  FastStaNodeKind kind : 2 = FastStaNodeKind::kSink;
  FastStaNodeDomain domain : 2 = FastStaNodeDomain::kClock;
  FastStaTransition clock_trigger_transition : 1 = FastStaTransition::kRise;
  bool pin_name_is_canonical : 1 = false;
  bool top_level : 1 = false;
  bool input : 1 = false;
  bool output : 1 = false;
  bool inout : 1 = false;
  bool clock_pin : 1 = false;
  bool clock_inactive : 1 = false;
  bool clock_edge_triggered : 1 = false;
  bool input_cap_profile_available : 1 = false;
  bool slew_limit_from_master : 1 = false;

  [[nodiscard]] auto side() const -> const FastStaNodeSide&
  {
    static const FastStaNodeSide empty;
    return _side ? *_side : empty;
  }
  auto editSide() -> FastStaNodeSide&
  {
    if (!_side) {
      _side = FastStaNodeSideRef::make();
    } else if (!_side.unique()) {
      _side = _side.clone();
    }
    return *_side;
  }
  [[nodiscard]] auto hasSide() const -> bool { return static_cast<bool>(_side); }

  [[nodiscard]] auto name() const -> std::string;
  [[nodiscard]] auto instName() const -> const std::string&;

  // Synthetic records and retired live pins own their identity.
  auto setName(std::string name) -> void { editSide().name = std::move(name); }
  auto setInstName(std::string name) -> void { editSide().inst_name = std::move(name); }
  auto retainIdentity() -> void
  {
    if (source_pin != nullptr) {
      setName(name());
      setInstName(instName());
      source_pin = nullptr;
    }
  }

  [[nodiscard]] auto cellMaster() const -> const std::string& { return text(side().master, &FastStaPinModel::master); }
  [[nodiscard]] auto portName() const -> const std::string& { return text(side().port, &FastStaPinModel::port); }
  [[nodiscard]] auto logicFunction() const -> const std::string& { return text(side().function, &FastStaPinModel::function); }
  [[nodiscard]] auto threeStateFunction() const -> const std::string& { return text(side().three_state, &FastStaPinModel::three_state); }
  [[nodiscard]] auto inputCaps() const -> const FastStaPinCaps&
  {
    static const FastStaPinCaps empty{};
    const auto& caps = side().caps;
    return caps ? *caps : source_model ? source_model->capacitance : empty;
  }

  auto setCellMaster(std::string name) -> void { editSide().master = std::move(name); }
  auto setPortName(std::string name) -> void { editSide().port = std::move(name); }
  auto setLogicFunction(std::string value) -> void { editSide().function = std::move(value); }
  auto setThreeStateFunction(std::string value) -> void { editSide().three_state = std::move(value); }
  auto setInputCaps(const FastStaPinCaps& caps) -> void { editSide().caps = caps; }

  [[nodiscard]] auto pinName() const -> std::string { return pin_name_is_canonical ? name() : side().pin_alias; }
  auto setPinName(const std::string& value) -> void
  {
    pin_name_is_canonical = value == name();
    if (hasSide() || (!pin_name_is_canonical && !value.empty())) {
      editSide().pin_alias = pin_name_is_canonical ? std::string{} : value;
    }
  }

  [[nodiscard]] auto clockTiming() const -> const FastStaTimingPoint& { return side().clock_scalar_timing.at(0U); }
  auto setClockTiming(const FastStaTimingPoint& value) -> void
  {
    if (value.valid) {
      editSide().clock_scalar_timing.at(0U) = value;
    } else if (hasSide()) {
      editSide().clock_scalar_timing = {};
    }
  }

  [[nodiscard]] auto inputCapPf() const -> double { return side().input_cap_pf.value_or(source_model ? source_model->input_cap_pf : 0.0); }

  auto setInputCapPf(double cap) -> void
  {
    if (cap != inputCapPf()) {
      editSide().input_cap_pf = cap;
    }
  }

  [[nodiscard]] auto maxSlewNs() const -> double { return side().max_slew_ns.value_or(source_model ? source_model->max_slew_ns : 0.0); }

  auto setUniformSlewLimit(double limit_ns, bool from_master) -> void
  {
    if (limit_ns != maxSlewNs()) {
      editSide().max_slew_ns = limit_ns;
    }
    slew_limit_from_master = from_master;
  }

 private:
  [[nodiscard]] auto text(const std::optional<std::string>& custom, const std::string* FastStaPinModel::* model) const -> const std::string&
  {
    static const std::string empty;
    return custom ? *custom : source_model != nullptr ? *(source_model->*model) : empty;
  }
};

static_assert(sizeof(FastStaOutputNets) == 8U);
static_assert(sizeof(FastStaNodeSideRef) == 8U);
static_assert(sizeof(FastStaNode) <= 48U);

struct FastStaNodeInit
{
  FastStaNodeKind kind = FastStaNodeKind::kSink;
  std::string name = "";
  std::string inst_name = "";
  std::string cell_master = "";
  FastStaPoint location{};
  double input_cap_pf = 0.0;
  std::array<std::array<double, 2U>, 2U> input_cap_pf_by_timing{};
  double max_slew_ns = 0.0;
  FastStaNetId incoming_net_id = kInvalidFastStaNetId;
  std::vector<FastStaNetId> output_net_ids;
  double internal_power_w = 0.0;
  double leakage_power_w = 0.0;
  double area_um2 = 0.0;
  std::array<FastStaTimingPoint, 2U> early_timing{};
  std::array<FastStaTimingPoint, 2U> late_timing{};
  std::array<std::vector<FastStaTimingPoint>, 2U> tagged_early_timing{};
  std::array<std::vector<FastStaTimingPoint>, 2U> tagged_late_timing{};
  double arrival_seed_early_ns = 0.0;
  double arrival_seed_late_ns = 0.0;
  double slew_seed_early_ns = 0.0;
  double slew_seed_late_ns = 0.0;
  bool top_level = false;
  FastStaNodeDomain domain = FastStaNodeDomain::kClock;
  std::string port_name = "";
  std::string logic_function = "";
  std::string clock_name = "";
  std::optional<bool> case_value = std::nullopt;
  bool input = false;
  bool output = false;
  bool clock_pin = false;
  bool clock_inactive = false;
  std::string clock_from_port = "";
  std::string clock_to_port = "";
  bool clock_edge_triggered = false;
  FastStaTransition clock_trigger_transition = FastStaTransition::kRise;
  bool input_cap_profile_available = false;
  bool slew_limit_from_master = false;
};

// A top-level IO pin that stays on a clock net without being a clock sink. It
// takes part only in input-graph snapshot matching; it is never a node of the
// clock context, never attached as an RC terminal, and never counted as a load.
struct FastStaNetIgnoreTerminal
{
  std::string name = "";
  FastStaPoint location{};
};

struct FastStaNet
{
  std::string name = "";
  FastStaNodeId driver_node_id = kInvalidFastStaNodeId;
  std::vector<FastStaNodeId> load_node_ids;
  std::vector<FastStaRcNodeId> load_rc_node_ids;
  std::vector<FastStaNetIgnoreTerminal> ignore_terminals;
  double wire_resistance_ohm = 0.0;
  double wire_cap_pf = 0.0;
  int64_t total_wirelength_dbu = 0;
  double load_cap_pf = 0.0;
  double max_cap_pf = 0.0;
  FastStaNetParasitic parasitic{};
  // Buffer-output propagation retains early/late rise/fall drivers. Nets
  // without a Liberty buffer driver use local input-port propagation and do
  // not allocate this state.
  std::vector<std::array<FastStaDmpDriverResult, 2U>> driver_timing_by_state;
  double switching_power_w = 0.0;
  double wire_delay_ns = 0.0;
  double max_fanout = 0.0;
  FastStaNetDomain domain = FastStaNetDomain::kClock;
  bool wire_delay_precomputed = false;
  bool cap_limit_from_master = false;
};

struct FastStaTimingArc
{
  FastStaPointIndex from_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex to_node_id = kInvalidFastStaPointIndex;
  FastStaSymbolId cell_master = 0U;
  FastStaSymbolId from_port = 0U;
  FastStaSymbolId to_port = 0U;
  bool positive_unate = false;
  bool negative_unate = false;
  bool clock_gate_boundary = false;
};

struct FastStaTimingLaunch
{
  FastStaPointIndex output_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex clock_node_id = kInvalidFastStaPointIndex;
  FastStaSymbolId cell_master = 0U;
  FastStaSymbolId clock_port = 0U;
  FastStaSymbolId output_port = 0U;
  FastStaTransition clock_transition = FastStaTransition::kRise;
};

struct FastStaTimingCheck
{
  FastStaPointIndex data_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex clock_node_id = kInvalidFastStaPointIndex;
  FastStaSymbolId cell_master = 0U;
  FastStaSymbolId clock_port = 0U;
  FastStaSymbolId data_port = 0U;
  FastStaTimingCheckKind kind = FastStaTimingCheckKind::kSetup;
  FastStaTransition clock_transition = FastStaTransition::kRise;
  bool clock_gating = false;
  bool asynchronous = false;
  double requirement_override_ns = std::numeric_limits<double>::quiet_NaN();
};

static_assert(sizeof(FastStaTimingArc) <= 24U);
static_assert(sizeof(FastStaTimingLaunch) <= 24U);
static_assert(sizeof(FastStaTimingCheck) <= 32U);

struct FastStaLogicEdge
{
  FastStaPointIndex to_node_id = kInvalidFastStaPointIndex;
  FastStaPointIndex model_index = 0U;
  // Cell arcs have no load slot. All stored net slots are checked indexes.
  FastStaPointIndex load_index = kInvalidFastStaPointIndex;

  [[nodiscard]] auto isNet() const -> bool { return load_index != kInvalidFastStaPointIndex; }
};

static_assert(sizeof(FastStaLogicEdge) == 3U * sizeof(FastStaPointIndex));

template <typename Edge>
struct FastStaLogicAdjacency
{
  std::vector<std::size_t> offsets;
  std::vector<Edge> edges;

  [[nodiscard]] auto size() const -> std::size_t { return offsets.empty() ? 0U : offsets.size() - 1U; }
  [[nodiscard]] auto at(std::size_t node) const -> std::span<const Edge>
  {
    const auto begin = offsets.at(node);
    return std::span{edges}.subspan(begin, offsets.at(node + 1U) - begin);
  }
};

struct FastStaLogicTraversal
{
  FastStaLogicAdjacency<std::pair<FastStaPointIndex, FastStaLogicEdge>> incoming;
  std::vector<std::vector<FastStaPointIndex>> nodes_by_level;
};

struct FastStaLogicPreparation
{
  std::vector<std::vector<FastStaLogicEdge>> outgoing;
  std::vector<std::size_t> indegree;
  FastStaLogicTraversal traversal;
  std::string diagnostic;
  // Number of back edges disabled to make the logic graph orderable. Non-zero
  // means the netlist contains a combinational loop; propagation continues on
  // the acyclic remainder. Reported by the layer that owns the logger.
  std::size_t disabled_loop_edge_count = 0U;
};

struct FastStaContext
{
  [[nodiscard]] auto logicGraph() const -> const FastStaLogicGraph&
  {
    static const FastStaLogicGraph empty;
    return _logic_graph ? *_logic_graph : empty;
  }

  auto editLogicGraph() -> FastStaLogicGraph&
  {
    if (!_logic_graph) {
      _logic_graph = std::make_shared<FastStaLogicGraph>();
    } else if (!_logic_graph.unique()) {
      _logic_graph = std::make_shared<FastStaLogicGraph>(*_logic_graph);
    }
    return *_logic_graph;
  }

  struct TimingClockNames
  {
    std::unordered_map<std::string, std::size_t> ids;
    std::vector<const std::string*> names{nullptr};
  };
  // Only retained clock-only proposals use this compact terminal snapshot.
  std::vector<FastStaPointIndex> retained_clock_terminal_slots;
  std::vector<FastStaClockTerminalTiming> retained_clock_terminals;
  std::shared_ptr<TimingClockNames> timing_clock_names;

  [[nodiscard]] auto timingClockIndex(const std::string& name) const -> std::uint16_t { return name.empty() ? 0U : timing_clock_names->ids.at(name); }

  [[nodiscard]] auto indexedTimingClock(std::uint16_t id) const -> const std::string&
  {
    static const std::string empty;
    return id == 0U ? empty : *timing_clock_names->names.at(id);
  }

  auto timingClockName(const std::string& name) -> const std::string*
  {
    if (name.empty()) {
      return nullptr;
    }
    if (!timing_clock_names) {
      timing_clock_names = std::make_shared<TimingClockNames>();
    }
    auto& index = *timing_clock_names;
    if (const auto found = index.ids.find(name); found != index.ids.end()) {
      return &found->first;
    }
    const auto [entry, inserted] = index.ids.try_emplace(name, index.names.size());
    index.names.push_back(&entry->first);
    return &entry->first;
  }

  using PinModelKey = std::tuple<FastStaSymbolId, FastStaSymbolId, FastStaSymbolId, FastStaSymbolId, FastStaPinCaps, double, double>;
  std::shared_ptr<FastStaSymbols> symbols;
  std::shared_ptr<std::map<PinModelKey, FastStaPinModel>> pin_models;

  auto pinModel(const std::string& master, const std::string& port, const std::string& function, const std::string& three_state, const FastStaPinCaps& caps,
                double input_cap_pf, double max_slew_ns) -> const FastStaPinModel*
  {
    if (!pin_models) {
      pin_models = std::make_shared<std::map<PinModelKey, FastStaPinModel>>();
    }
    const PinModelKey key{intern(master), intern(port), intern(function), intern(three_state), caps, input_cap_pf, max_slew_ns};
    const auto& [m, p, f, t, profile, cap, slew] = key;
    return &pin_models->try_emplace(key, FastStaPinModel{&symbol(m), &symbol(p), &symbol(f), &symbol(t), profile, cap, slew}).first->second;
  }

  auto intern(const std::string& name) -> FastStaSymbolId
  {
    if (name.empty()) {
      return 0U;
    }
    if (!symbols) {
      symbols = std::make_shared<FastStaSymbols>();
    }
    return symbols->intern(name);
  }

  [[nodiscard]] auto symbol(FastStaSymbolId id) const -> const std::string&
  {
    static const FastStaSymbols empty;
    return (symbols ? *symbols : empty).get(id);
  }

  Wrapper* wrapper = nullptr;
  std::string clock_name = "";
  std::string clock_net_name = "";
  double clock_period_ns = 0.0;
  double root_input_slew_ns = 0.0;
  std::size_t worker_count = 4U;
  int32_t dbu_per_um = 0;
  int routing_layer = 0;
  std::vector<unsigned> clock_layers;
  std::optional<double> wire_width_um = std::nullopt;
  // Design-wide SDC capacitance limit, empty when no SDC rule governs the nets. It
  // survives incremental resizing because a new master may only tighten it.
  std::optional<double> sdc_max_cap_pf = std::nullopt;
  std::optional<double> sdc_max_transition_ns = std::nullopt;
  FastStaNodeId source_node_id = kInvalidFastStaNodeId;
  // Complete logic waveforms are published separately from physical nodes.
  LogicTimingBuffers logic_timing;

  std::shared_ptr<const fast_sta::LogicAnalysis> compact_logic_timing;

  [[nodiscard]] auto nodeTiming(FastStaNodeId id, bool early) const -> FastStaTimingEdges;
  [[nodiscard]] auto logicTimingSources(FastStaNodeId id, bool early, std::size_t edge, FastStaTimingPoint& scratch) const
      -> std::span<const FastStaTimingPoint>;
  void expandLogicTiming();

  [[nodiscard]] auto logicTags(FastStaNodeId id, bool early) const -> const FastStaLogicTags&
  {
    static const FastStaLogicTags empty;
    const auto found = logic_tags_by_node.find(id);
    if (found == logic_tags_by_node.end()) {
      return empty;
    }
    return early ? found->second.early : found->second.late;
  }

  auto takeLogicTags(FastStaNodeId id, bool early) -> FastStaLogicTags
  {
    const auto found = logic_tags_by_node.find(id);
    if (found == logic_tags_by_node.end()) {
      return {};
    }
    auto& tags = early ? found->second.early : found->second.late;
    FastStaLogicTags result = std::move(tags);
    if (!found->second.early.hasValue() && !found->second.late.hasValue()) {
      logic_tags_by_node.erase(found);
    }
    return result;
  }

  auto setLogicTags(FastStaNodeId id, bool early, FastStaLogicTags tags) -> void
  {
    const auto found = logic_tags_by_node.find(id);
    if (!tags.hasValue()) {
      if (found != logic_tags_by_node.end()) {
        auto& destination = early ? found->second.early : found->second.late;
        destination = {};
        if (!found->second.early.hasValue() && !found->second.late.hasValue()) {
          logic_tags_by_node.erase(found);
        }
      }
      return;
    }
    auto& destination = early ? logic_tags_by_node[id].early : logic_tags_by_node[id].late;
    destination = std::move(tags);
  }

  auto swapLogicTags(FastStaNodeId id, bool early, FastStaLogicTags& tags) -> void
  {
    auto found = logic_tags_by_node.find(id);
    if (found == logic_tags_by_node.end() && !tags.hasValue()) {
      return;
    }
    auto& entry = logic_tags_by_node[id];
    auto& destination = early ? entry.early : entry.late;
    std::swap(destination, tags);
    if (!entry.early.hasValue() && !entry.late.hasValue()) {
      logic_tags_by_node.erase(id);
    }
  }

  std::vector<FastStaNode> nodes;
  std::unordered_map<FastStaNodeId, FastStaNodeLogicTags> logic_tags_by_node;
  // A route-only snapshot can preserve resident terminal IDs without keeping
  // a dense copy of all signal pins.
  std::unordered_map<FastStaNodeId, FastStaRouteTerminal> route_source_nodes;
  std::vector<FastStaNet> nets;
  std::vector<std::shared_ptr<const void>> signal_rc_storage;
  [[nodiscard]] auto netLoads(const FastStaNet& net) const -> std::span<const FastStaNodeId> { return net.loads(logicGraph().signal_net_loads); }

  std::unordered_map<std::string, FastStaNodeId> node_id_by_name;
  std::shared_ptr<FastStaLivePins> live_pins;
  [[nodiscard]] auto findNodeId(const std::string& name) const -> FastStaNodeId;
  std::unordered_map<std::string, FastStaNodeId> buffer_input_node_id_by_inst;
  std::unordered_map<std::string, FastStaNodeId> buffer_output_node_id_by_inst;
  std::unordered_map<std::pair<int, int>, FastStaNodeId, FastStaPointKeyHash> node_id_by_location;
  std::unordered_map<std::string, FastStaNetId> net_id_by_name;
  [[nodiscard]] auto findNetId(const std::string& name) const -> FastStaNetId;
  std::unordered_map<std::string, FastStaLibertyCell> liberty_cell_by_master;
  FastStaSkewSummary skew{};
  FastStaPowerSummary power{};
  bool timing_valid = false;
  bool logic_tags_valid = false;
  bool power_valid = false;
  bool clock_trial_active = false;
  // Clock-only candidate propagation is usable for skew/electrical screening;
  // a complete timing publication still requires FastStaTiming::update.
  bool clock_timing_valid = false;
  std::vector<FastStaTimingRelationFact> timing_relations;
  std::vector<FastStaStoredCheck> stored_checks;

  // Deferred synthesis publication keeps the exact numeric facts and resolves
  // display names only when a caller requests a full relation.
  auto materializeTimingRelations() const -> std::vector<FastStaTimingRelationFact>
  {
    if (stored_checks.empty()) {
      return timing_relations;
    }
    std::vector<FastStaTimingRelationFact> result;
    result.reserve(stored_checks.size());
    for (const auto& check : stored_checks) {
      result.push_back(check.materialize(*this));
    }
    return result;
  }
  FastStaTimingSeedSet timing_relation_seeds{};
  FastStaTimingSummary timing_summary{};
  SdcClockData constraints{};
  // Preserve declarations before generated-clock inference and resolution.
  SdcClockData input_constraints{};
  std::unordered_map<std::string, bool> case_values;
  std::vector<FastStaNodeId> clock_source_node_ids;
  using InitialNodeState = std::pair<FastStaNodeKind, FastStaNodeDomain>;
  std::unordered_map<FastStaNodeId, InitialNodeState> initial_clock_nodes;
  std::unordered_map<FastStaNetId, FastStaNetDomain> initial_clock_nets;
  bool clock_domain_initialized = false;
  // Scoped to constraint preparation of an in-place topology transaction.
  const std::function<void(FastStaNodeId)>* prepare_node_undo = nullptr;

  auto editPreparedNode(FastStaNodeId id) -> FastStaNode&
  {
    if (prepare_node_undo) {
      (*prepare_node_undo)(id);
    }
    return nodes.at(id);
  }

  [[nodiscard]] auto initialNodeState(FastStaNodeId id) const -> InitialNodeState
  {
    if (const auto found = initial_clock_nodes.find(id); found != initial_clock_nodes.end()) {
      return found->second;
    }
    return {nodes[id].kind, nodes[id].domain};
  }

  auto editClockDomainNode(FastStaNodeId id) -> FastStaNode&
  {
    auto& node = editPreparedNode(id);
    initial_clock_nodes.try_emplace(id, InitialNodeState{static_cast<FastStaNodeKind>(node.kind), static_cast<FastStaNodeDomain>(node.domain)});
    return node;
  }

  std::unordered_map<std::string, FastStaNodeId> initial_buffer_inputs;
  std::unordered_map<std::string, FastStaNodeId> initial_buffer_outputs;
  std::uint64_t liberty_revision = 0U;
  std::unordered_map<FastStaNodeId, std::array<std::array<double, 2U>, 2U>> unconstrained_io_caps;
  std::vector<FastStaNodeId> owned_clock_node_ids;
  std::vector<FastStaNodeId> owned_clock_sink_node_ids;
  bool owner_clock_scope_available = false;
  bool propagate_all_clocks = false;
  // Original input objects retain their IDs; CTS-only objects occupy the suffix.
  std::size_t input_node_count = 0U;
  std::size_t input_net_count = 0U;
  std::vector<FastStaNodeId> clock_overlay_node_ids;
  std::vector<FastStaNetId> clock_overlay_net_ids;
  std::vector<FastStaClockRouteGeometry> clock_routes;
  bool clock_routes_complete = true;
  std::shared_ptr<const FastStaLogicPreparation> logic_preparation;

 private:
  std::shared_ptr<FastStaLogicGraph> _logic_graph;
};

}  // namespace icts
