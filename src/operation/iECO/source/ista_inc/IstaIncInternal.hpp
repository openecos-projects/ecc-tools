// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ieco/design_view.hpp"
#include "ieco/event_bus.hpp"
#include "ieco/timing_view.hpp"
#include "timing_backend.hpp"

#include "Database.hpp"
#include "DelayCalculator.hpp"
#include "EarlyDelayCoverage.hpp"
#include "ParasiticDmpModel.hpp"
#include "common/AnalysisType.hpp"
#include "common/TransType.hpp"
#include "liberty/LibertyCell.hpp"
#include "liberty/LibertyLibrary.hpp"
#include "liberty/LogicExpression.hpp"
#include "liberty/TimingArc.hpp"
#include "liberty/TimingArcSense.hpp"
#include "liberty/TimingCheckArc.hpp"
#include "liberty/TimingTable.hpp"
#include "sdc/ExceptionMatcher.hpp"
#include "sdc/Sdc.hpp"
#include "sdc/TimingDerates.hpp"

namespace ieco {

namespace ista_inc_detail {

constexpr float kPosInf = std::numeric_limits<float>::infinity();
constexpr float kNegInf = -std::numeric_limits<float>::infinity();
constexpr double kConvergeEpsS = 1e-15;  // 0.001 ps

inline RiseFall rfAt(int r) { return r ? RiseFall::kFall : RiseFall::kRise; }
inline ista::AnalysisType analysisAt(int m) {
  return m ? ista::AnalysisType::kMin : ista::AnalysisType::kMax;
}
inline float openRequired(int m) { return m ? kNegInf : kPosInf; }
inline void tighten(float& value, float candidate, int m) {
  value = m ? std::max(value, candidate) : std::min(value, candidate);
}
inline int modeIdx(CornerMode m) { return m == CornerMode::kLate ? 0 : 1; }
inline int rfIdx(RiseFall rf) { return rf == RiseFall::kRise ? 0 : 1; }
inline ista::AnalysisType toIstaMode(CornerMode m) {
  return m == CornerMode::kLate ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
}
inline ista::TransType toIstaRf(RiseFall rf) {
  return rf == RiseFall::kRise ? ista::TransType::kRise : ista::TransType::kFall;
}
inline double normalizeThresholdPct(double pct, double fallback) {
  double v = pct;
  if (v > 1.0) v *= 0.01;
  return (std::isfinite(v) && v > 0.0 && v < 1.0) ? v : fallback;
}

inline float evalIstaTableSi(const ista::TimingTable& tbl, double in_slew_s, double cap_f,
                             double time_scale, double cap_scale) {
  auto& mutable_tbl = const_cast<ista::TimingTable&>(tbl);
  if (mutable_tbl.get_value_list().empty()) return kPosInf;
  const double ts = (time_scale > 0.0) ? time_scale : 1.0;
  const double cs = (cap_scale > 0.0) ? cap_scale : 1.0;
  const double slew_tbl = std::max(0.0, in_slew_s) * 1e9 * ts;
  const double cap_tbl = std::max(0.0, cap_f) * 1e12 * cs;
  const double raw = mutable_tbl.findValue(slew_tbl, cap_tbl);
  if (!std::isfinite(raw)) return kPosInf;
  return static_cast<float>((raw / ts) * 1e-9);
}

bool isBusMember(std::string_view name, std::string_view bus);
uint32_t computeStackDepthFromExpr(const ista::LogicExpression& expr);

}  // namespace ista_inc_detail

// ============================================================================
// IstaIncBackend — Dual-Corner Incremental STA Reusing Real iSTA Calculators
// ============================================================================
struct IstaIncBackend final : public ITimingBackend, public DesignEventListener {
  struct ArcTablePair {
    ista::TimingArc* raw_arc = nullptr;  // Non-owning ptr into max_db or min_lib LibertyCell
    ista::TimingArcSense sense = ista::TimingArcSense::kPositive;
    bool is_clock = false;
    bool has_delay[2] = {false, false};
    bool has_slew[2] = {false, false};
    ista::TimingTable delay_tbl[2];
    ista::TimingTable slew_tbl[2];
    double time_scale = 1.0;
    double cap_scale = 1.0;
    double slew_derate = 1.0;
    double slew_span_rise = 0.4;
    double slew_span_fall = 0.4;

    uint8_t transitionMask() const {
      return ista::delayVariantTransitionMask(is_clock, raw_arc && raw_arc->isThreeStateArc(),
          raw_arc ? raw_arc->get_trigger_trans_type() : ista::TransType::kNone, sense, has_delay[0], has_delay[1]);
    }

    bool supportsDelay(bool clock_arc, std::optional<RiseFall> input, int out_rf) const {
      if (!input) return has_delay[out_rf];
      if (clock_arc && !is_clock) return false;
      const int bit = 2 * ista_inc_detail::rfIdx(*input) + out_rf;
      return (transitionMask() & (1u << bit)) != 0;
    }
  };

  struct CellArcModel {
    std::string in_term;
    std::string out_term;
    // Roles and lanes use the same corner index: [0]=kLate/kMax, [1]=kEarly/kMin.
    bool has_corner_arc[2] = {false, false};
    bool is_clock_arc[2] = {false, false};
    bool is_latch_data_arc[2] = {false, false};
    bool is_comb_data_arc[2] = {false, false};
    bool late_only_gate_clock = false;
    bool early_uses_min_override = false;
    bool had_rejected_min_arc = false;
    std::vector<ArcTablePair> lanes[2];

    // Early timing may borrow late tables only for an arc present in that corner.
    std::span<const ArcTablePair> effectiveLanes(int m) const {
      if (!has_corner_arc[m]) return {};
      return lanes[m].empty() ? lanes[0] : lanes[m];
    }

    bool anyClockArc() const { return is_clock_arc[0] || is_clock_arc[1]; }
    bool anyCombDataArc() const { return is_comb_data_arc[0] || is_comb_data_arc[1]; }
  };

  struct PortModel {
    std::string name;
    bool is_input = false;
    bool is_output = false;
    bool is_clock[2] = {false, false};
    bool is_three_state = false;
    float cap_f[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};  // [mode][rf]
    float max_slew_s = ista_inc_detail::kPosInf;
    float max_cap_f = ista_inc_detail::kPosInf;
    float max_fanout = ista_inc_detail::kPosInf;
    float fanout_load = 1.0f;
    std::vector<LogicTermToken> func_tokens;
    std::vector<LogicTermToken> three_state_tokens;
  };

  struct MasterModel {
    bool valid = false;
    bool is_sequential = false;
    bool is_clock_gating = false;
    bool is_sequential_corner[2] = {false, false};
    bool is_clock_gating_corner[2] = {false, false};
    bool has_transparent_latch_data_arc[2] = {false, false};
    bool has_comb_data_arc[2] = {false, false};
    bool has_conditional_timing = false;
    bool has_constant_output = false;
    bool is_falling_edge = false;
    bool is_macro = false;
    bool is_buffer = false;
    bool is_inverter = false;
    bool is_three_state = false;
    uint32_t stack_depth = 1;
    double leakage_w = 0.0;
    double lib_area = 0.0;
    float drive_res_ohm[2] = {0.0f, 0.0f};
    float setup_margin_s = 0.0f;
    float hold_margin_s = 0.0f;
    double in_thr_rise = 0.5;
    double in_thr_fall = 0.5;
    double slew_lo_rise = 0.3;
    double slew_hi_rise = 0.7;
    double slew_lo_fall = 0.3;
    double slew_hi_fall = 0.7;
    double slew_derate = 1.0;
    std::string lib_name;
    std::string equiv_sig;
    std::unordered_map<std::string, PortModel> ports;
    std::unordered_set<std::string> three_state_ports;
    std::unordered_set<std::string> three_state_buses;
    std::unordered_set<std::string> check_data_ports;
    std::unordered_set<std::string> async_check_data_ports;
    std::vector<CellArcModel> arcs;
    // Live iSTA TimingCheckArc pointers for exact 2D CheckDelayCalculator evaluation
    std::vector<ista::TimingCheckArc*> check_arcs[2];  // [0]=max_lib, [1]=min_lib

    bool canPropagateThrough(int m) const {
      return !is_sequential_corner[m] || is_clock_gating_corner[m] ||
             has_transparent_latch_data_arc[m] || has_comb_data_arc[m];
    }

    bool canPropagateThroughAny() const { return canPropagateThrough(0) || canPropagateThrough(1); }

    bool isDataArc(const CellArcModel& arc, int m) const {
      return arc.has_corner_arc[m] && !arc.is_clock_arc[m] &&
             (!is_sequential_corner[m] || arc.is_latch_data_arc[m] || arc.is_comb_data_arc[m]);
    }

    bool isGateClockArc(const CellArcModel& arc, int m) const {
      if (!is_clock_gating_corner[m] || !arc.has_corner_arc[m]) return false;
      if (arc.is_clock_arc[m]) return true;
      const auto port = ports.find(arc.in_term);
      return port != ports.end() && port->second.is_clock[m];
    }

    bool isDataArcAny(const CellArcModel& arc) const { return isDataArc(arc, 0) || isDataArc(arc, 1); }
  };

  using TagId = uint32_t;
  enum class LaunchClass : uint8_t { kReg, kIo };

  // Pin identities belong to the winning arrival, never to the equivalence key.
  struct PathTag {
    LaunchClass source;
    uint32_t launch_clk_id;
    RiseFall launch_edge;
    uint32_t launch_edge_index;
    uint32_t exc_state_id = 0;
    uint32_t start_spec_class_id = 0;
    auto operator<=>(const PathTag&) const = default;
  };

  template <typename T>
  struct InternTable {
    std::vector<T> values;
    std::map<T, uint32_t> ids;
    void truncate(size_t size) {
      while (values.size() > size) {
        ids.erase(values.back());
        values.pop_back();
      }
    }
    uint32_t intern(const T& value) {
      auto [it, added] = ids.try_emplace(value, values.size());
      if (added) values.push_back(value);
      return it->second;
    }
  };
  InternTable<std::string> clocks;
  std::vector<const ista::TimingClock*> clock_defs;
  uint64_t sdc_revision = 0;
  InternTable<std::vector<int32_t>> exception_states;
  InternTable<std::vector<int>> start_classes;
  InternTable<PathTag> tags;
  bool has_through_exceptions = false;
  ista::ExceptionThroughIndex through_index;
  std::map<std::tuple<uint32_t, PinId, RiseFall, PinId>, uint32_t> through_cache;

  struct PathLane {
    TagId tag = 0;
    PinId start_pin = kInvalidId;
    PinId launch_clk_pin = kInvalidId;
    int8_t launch_clk_rf = 0;
    PinId pred_pin = kInvalidId;
    TagId pred_tag = 0;
    RiseFall pred_rf = RiseFall::kRise;
    float arrival_s = 0;
    float required_s = ista_inc_detail::kPosInf;
    float endpoint_required_s = ista_inc_detail::kPosInf;
    float downstream_required_s = ista_inc_detail::kPosInf;
    float slew_s = 0;
    float launch_time_s = 0;
    const ista::TimingArc* driver_arc = nullptr;

    float slack(int m) const { return m ? arrival_s - required_s : required_s - arrival_s; }
    float endpointSlack(int m) const { return m ? arrival_s - endpoint_required_s : endpoint_required_s - arrival_s; }
  };
  using Lanes = std::vector<PathLane>;
  static const PathLane* lookup(const Lanes& lanes, TagId id) {
    for (const auto& lane : lanes) if (lane.tag == id) return &lane;
    return nullptr;
  }

  // Retain losing fanins too. The reverse pass must use the same derated
  // DMP delay and exception-state transition as the forward pass.
  struct LaneArc {
    PinId from;
    TagId from_tag, to_tag;
    int8_t mode, in_rf, out_rf;
    float delay_s;
  };
  struct ClockEdge {
    PinId pin = kInvalidId;
    uint32_t clock = 0;
    uint32_t index = 0;
    int local_rf = 0;
    float latency_s = 0, source_s = 0, slew_s = 0, uncertainty_s = 0;
  };
  struct LaunchLane {
    ClockEdge edge;
    TagId tag;
    float delay_s;
    float slew_s;
  };
  struct Capture {
    ClockEdge edge;
    std::optional<ista::TimingIoDelay> output;
    bool fallback = false;
    bool check = false;
    bool gating_hold = false;
    bool is_async = false;
    std::optional<ista::TimingCheckType> check_type;
    std::string capture_clock;
  };
  struct Boundaries {
    std::vector<LaunchLane> launches[2][2];
    std::vector<Capture> captures[2][2];
  };
  std::unordered_map<PinId, Boundaries> boundaries;
  struct AuthSupplyTie {
    bool value = false;
    std::string orig_net;  // Empty for a SPECIALNETS tie without a regular net.
  };
  std::unordered_map<std::string, AuthSupplyTie> auth_supply_ties;
  std::unordered_map<PinId, bool> live_pin_const;
  std::unordered_map<NetId, bool> live_net_const;
  std::unordered_set<InstId> live_clock_insts;
  uint64_t reconciled_topo_seq = 0;
  std::vector<MasterId> synced_inst_master;

  struct EndpointSlacks {
    float global[2] = {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf};
    float reg2reg[2] = {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf};
    float reg2icg[2] = {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf};
    float io[2] = {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf};
  };

  struct PinState {
    Lanes lanes[2][2];
    std::vector<LaneArc> incoming;
    EndpointSlacks slacks;
    float arrival[2][2] = {{ista_inc_detail::kNegInf, ista_inc_detail::kNegInf},
                           {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf}};
    float slew[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float required[2][2] = {{ista_inc_detail::kPosInf, ista_inc_detail::kPosInf},
                            {ista_inc_detail::kNegInf, ista_inc_detail::kNegInf}};
    float ext_load_f[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float max_slew_s = ista_inc_detail::kPosInf;
    float max_cap_f = ista_inc_detail::kPosInf;
    float max_fanout = ista_inc_detail::kPosInf;
    float sdc_max_slew_s = ista_inc_detail::kPosInf;
    float sdc_max_cap_f = ista_inc_detail::kPosInf;
    float sdc_max_fanout = ista_inc_detail::kPosInf;
    MasterId last_limit_master = kInvalidId;
    float clk_latency_offset_s = 0.0f;
    int32_t level = 0;
    bool is_async_check_endpoint = false;
    bool is_startpoint = false;
    bool is_startpoint_corner[2] = {false, false};
    bool is_endpoint = false;
    bool is_clock = false;
    bool is_clock_corner[2] = {false, false};
    bool is_static_clock_corner[2] = {false, false};

    void resetClockRole() {
      for (int m = 0; m < 2; ++m) is_clock_corner[m] = is_static_clock_corner[m];
      is_clock = is_clock_corner[0] || is_clock_corner[1];
    }
  };

  struct ClockNodeState {
    // Same-corner late/early clock arrivals for OCV + exact LCA CPPR:
    // [corner 0=setup/max_lib, 1=hold/min_lib][rf 0=R, 1=F]
    float arr_late[2][2] = {{ista_inc_detail::kNegInf, ista_inc_detail::kNegInf}, {ista_inc_detail::kNegInf, ista_inc_detail::kNegInf}};
    float arr_early[2][2] = {{ista_inc_detail::kPosInf, ista_inc_detail::kPosInf}, {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf}};
    float slew[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float cppr_spread[2][2] = {};
    float period_s[2] = {};
    float setup_unc_s[2] = {};
    float hold_unc_s[2] = {};
    PinId parent_pin[2][2] = {{kInvalidId, kInvalidId}, {kInvalidId, kInvalidId}};
    int8_t parent_rf[2][2] = {{-1, -1}, {-1, -1}};
    int32_t depth[2][2] = {};
    bool valid_trans[2][2] = {};
    bool valid_corner[2] = {false, false};
    bool valid = false;

    void inheritClock(const ClockNodeState& parent, PinId pin, int m, int r, int input_rf) {
      period_s[m] = parent.period_s[m];
      setup_unc_s[m] = parent.setup_unc_s[m];
      hold_unc_s[m] = parent.hold_unc_s[m];
      parent_pin[m][r] = pin;
      parent_rf[m][r] = static_cast<int8_t>(input_rf);
      depth[m][r] = parent.depth[m][input_rf] + 1;
      valid_trans[m][r] = true;
      valid_corner[m] = valid = true;
    }
  };

  struct SinkRcInfo {
    PinId pin = kInvalidId;
    float elmore_s = 0.0f;
    ista::ParasiticDmpLoadModel load_model;
    // Pure-function memo for DmpDelayCalculator::receiverResponse keyed by (drv_arc, drv_slew_s)
    mutable const ista::TimingArc* memo_arc = nullptr;
    mutable float memo_drv_slew_s = -1.0f;
    mutable float memo_wire_delay_s = 0.0f;
    mutable float memo_sink_slew_s = 0.0f;
  };

  struct DmpMemoSlot {
    const ista::TimingArc* arc = nullptr;
    float in_slew_s = -1.0f;
    float delay_s = 0.0f;
    float slew_s = 0.0f;
    float ceff_f = 0.0f;
  };

  struct NetRcEvalData {
    uint64_t cap_hash = 0;
    ista::ParasiticDmpModel dmp_model[2][2];
    std::vector<SinkRcInfo> sinks[2][2];  // Sorted by PinId
    mutable std::array<DmpMemoSlot, 8> dmp_memo[2][2];
    mutable uint8_t dmp_memo_next[2][2] = {{0, 0}, {0, 0}};

    const SinkRcInfo* findSink(int m, int r, PinId pid) const {
      const auto& v = sinks[m][r];
      if (v.size() <= 16) {
        for (const auto& s : v) {
          if (s.pin == pid) return &s;
        }
        return nullptr;
      }
      auto it = std::lower_bound(v.begin(), v.end(), pid,
                                 [](const SinkRcInfo& a, PinId p) { return a.pin < p; });
      return (it != v.end() && it->pin == pid) ? &(*it) : nullptr;
    }
  };

  struct NetTimingCache {
    bool has_rc_tree[2] = {false, false};
    std::shared_ptr<const NetRcTree> rc_tree[2];  // [0]=kLate, [1]=kEarly (COW for O(1) TrialScope)
    std::shared_ptr<NetRcEvalData> eval_data;     // Rebuilt COW in ensureNetRcEvaluated
    float total_cap_f[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float ceff_f[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float driver_res_hint[2] = {0.0f, 0.0f};
    bool has_dmp_pi[2][2] = {{false, false}, {false, false}};
    const ista::TimingArc* last_driver_arc[2][2] = {{nullptr, nullptr}, {nullptr, nullptr}};
    bool rc_eval_dirty = true;
  };

  struct DmpArcEvalResult {
    float delay_s = ista_inc_detail::kPosInf;
    float slew_s = ista_inc_detail::kPosInf;
    float ceff_f = 0.0f;
    const ista::TimingArc* winning_arc = nullptr;
    bool valid = false;
    bool used_dmp = false;
  };

  struct SavedInstSnapshot {
    InstId inst = kInvalidId;
    PointDbu loc{};
  };

  // Pin states are already saved by saveTopology(). Their lane IDs refer to
  // these tables, which a boundary rebuild replaces instead of appending to.
  struct BoundarySnapshot {
    decltype(boundaries) pins;
    decltype(live_pin_const) pin_constants;
    decltype(live_net_const) net_constants;
    decltype(live_clock_insts) clock_insts;
    std::vector<PinId> starts, ends;
    decltype(clocks) clock_names;
    decltype(clock_defs) definitions;
    decltype(tags) path_tags;
    decltype(exception_states) states;
    decltype(start_classes) classes;
    decltype(through_index) index;
    bool has_through;
    uint64_t revision;
  };

  struct TrialSandboxFrame {
    uint64_t scope_id = 0;
    uint64_t saved_topo_seq = 0;
    uint64_t last_ended_tx = 0;
    std::vector<MasterId> saved_inst_master;
    std::vector<PinId> cone_pins;
    std::vector<PinId> boundary_pins;
    std::unordered_set<PinId> cone_set;
    std::unordered_set<PinId> boundary_set;
    std::vector<std::pair<PinId, PinState>> saved_states;
    std::unordered_map<PinId, size_t> saved_pin_index;
    std::vector<SavedInstSnapshot> saved_insts;
    std::unordered_set<InstId> saved_inst_set;
    std::vector<std::pair<NetId, NetTimingCache>> saved_net_caches;
    std::unordered_set<NetId> saved_net_cache_set;
    size_t orig_pin_state_size = 0;
    size_t orig_net_cache_size = 0;
    size_t orig_tags = 0, orig_states = 0;
    bool saved_propagated = false;
    TimingMetrics saved_metrics;
    TrialTimingResult saved_detail;
    TimingGroupMetrics saved_groups;
    bool saved_topo_dirty = false;
    bool saved_boundaries_dirty = false;
    std::unique_ptr<BoundarySnapshot> saved_boundaries;
    bool saved_drv_dirty = false;
    bool used_local_eval = false;
    bool requires_full = false;
    bool saved_topology = false;
    bool saved_drv = false;
    std::vector<PinId> topo_order;
    std::unordered_set<uint64_t> loop_cut_edges;
    std::vector<ClockNodeState> clocks;
    std::unordered_set<NetId> clock_nets[2];
    std::vector<NetId> design_clock_nets;
    std::unordered_set<PinId> slew;
    std::unordered_set<NetId> cap, fanout;
  };

  DesignView& design;
  EventBus& bus;

  ista::Database* max_db = nullptr;
  ista::DelayCalculator* max_dcalc = nullptr;
  ista::Database* min_db = nullptr;
  ista::DelayCalculator* min_dcalc = nullptr;
  std::shared_ptr<ista::LibertyLibrary> owned_min_liberty;

  bool attached = false;
  bool dual_corner = false;
  bool propagated_clock = false;
  bool boundaries_dirty = false;
  bool topo_dirty = true;
  bool metrics_dirty = true;

  float primary_clk_period_s = 0.0f;
  float design_max_slew_s = ista_inc_detail::kPosInf;
  float design_max_cap_f = ista_inc_detail::kPosInf;
  float design_max_fanout = ista_inc_detail::kPosInf;
  float override_max_fanout = ista_inc_detail::kPosInf;
  float default_in_slew_s = 20e-12f;  // 20ps fallback if unconstrained
  float rc_slew_factor = 2.1972f;     // ln(upper/lower) / slew_derate
  std::unordered_set<NetId> propagated_clock_nets[2];
  std::vector<NetId> design_clock_nets;

  std::vector<MasterModel> master_models;
  std::unordered_map<std::string, std::vector<MasterId>> equiv_groups;

  std::vector<PinState> pin_states;
  std::vector<ClockNodeState> clk_nodes;
  std::vector<NetTimingCache> net_caches;
  std::vector<PinId> topo_order;
  std::unordered_set<uint64_t> loop_cut_edges;
  static uint64_t loopEdgeKey(PinId u, PinId v) {
    return (static_cast<uint64_t>(u) << 32) | static_cast<uint64_t>(v);
  }
  std::vector<PinId> endpoints;
  std::vector<PinId> startpoints;

  std::unordered_set<NetId> dirty_nets;
  std::unordered_set<InstId> dirty_insts;
  std::unordered_set<PinId> slew_viol_pins;
  std::unordered_set<NetId> cap_viol_nets;
  std::unordered_set<NetId> fo_viol_nets;
  bool drv_sets_dirty = true;
  TimingMetrics cached_metrics;
  TrialTimingResult cached_detail;
  TimingGroupMetrics cached_groups;

  uint64_t next_scope_id = 1;
  std::vector<TrialSandboxFrame> trial_stack;

  IstaIncBackend(DesignView& d, EventBus& b) : design(d), bus(b) {}
  ~IstaIncBackend() override {
    if (attached) bus.unsubscribe(this);
  }

  // --- ITimingBackend Overrides (defined in IstaIncEngine.cpp) ---
  TimingBackendKind kind() const override { return TimingBackendKind::kIstaInc; }
  bool attachFromIsta(ista::Database* max_db_in, ista::DelayCalculator* max_dcalc_in,
                      ista::Database* min_db_in, ista::DelayCalculator* min_dcalc_in) override;
  bool loadMinCornerLiberty(const std::vector<std::string>& min_lib_paths) override;
  void detach() override;
  bool isAttached() const override;
  bool hasDualCorner() const override;
  void syncFromAuthoritativeSta() override;
  void markDirtyNet(NetId net) override;
  void markDirtyInst(InstId inst) override;
  void updateIncremental() override;
  uint64_t beginTrialScope(std::span<const InstId> seed_insts) override;
  TimingMetrics evaluateTrialScope(uint64_t scope_id) override;
  void endTrialScope(uint64_t scope_id) override;
  TimingMetrics globalMetrics() const override;
  TrialTimingResult globalMetricsDetailed() const override;
  TimingGroupMetrics groupMetrics() const override;
  MeasuredEndpointPins measuredEndpointPins() const override;
  TrialTimingResult evaluateTrialScopeDetailed(uint64_t scope_id, TrialAccuracy accuracy) override;
  PinPathTiming pinWorstPathTiming(PinId pin, CornerMode mode) const override;
  void rebuildAllDrvSets() override;
  const PathLane* worstLane(PinId pin, int mode, int rf = -1) const;
  const PathLane* worstEndpointLane(PinId pin, int mode, int rf = -1) const;
  bool localTrial() const { return !trial_stack.empty() && trial_stack.back().used_local_eval; }
  bool hasBoundaryRoles(MasterId mid) const;
  bool changesBoundaries(MasterId old_mid, MasterId new_mid) const;
  bool touchesBoundary(PinId pin, NetId net) const;
  bool affectsCaseValues(InstId iid, MasterId mid) const;
  bool clockPinCapChanged(MasterId old_mid, MasterId new_mid, std::string_view term) const;
  void resetTopologyCursor();
  void reconcilePausedTopologyMutations(bool advance_cursor);
  void markTrialMoves(const TrialSandboxFrame& frame);
  void saveBoundaries();
  void savePin(PinId pid);
  void saveNet(NetId nid);
  void saveDrv();
  void saveTopology();
  float pinArrival(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinRequired(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinSlack(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinWorstSlack(PinId pin, CornerMode mode) const override;
  float endpointWorstSlack(PinId pin, CornerMode mode) const override;
  float pinSlew(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinMaxSlewLimit(PinId pin) const override;
  float pinMaxCapLimit(PinId pin) const override;
  float pinMaxFanoutLimit(PinId pin) const override;
  float pinInputCap(PinId pin, CornerMode mode, RiseFall rf) const override;
  float netTotalCap(NetId net, CornerMode mode) const override;
  float elmoreDelay(PinId sink_pin, CornerMode mode, RiseFall rf) const override;
  std::vector<PathEndSummary> findPathEnds(CornerMode mode, uint32_t max_paths) const override;
  void ensureRequiredsReady() const override;
  std::vector<PinId> allEndpointPins() const override;
  std::vector<TimingFaninArc> pinFaninArcs(PinId pin, CornerMode mode) const override;
  uint32_t pinClockDomainId(PinId pin, CornerMode mode) const override;
  bool isEndpointPin(PinId pin) const override;
  bool isStartpointPin(PinId pin) const override;
  bool isClockPin(PinId pin) const override;
  bool isClockPin(PinId pin, CornerMode mode) const override;
  bool isClockNet(NetId net) const override;
  float primaryClockPeriod() const override;
  float designMaxSlewLimit() const override;
  float designMaxCapLimit() const override;
  float designMaxFanoutLimit() const override;
  void setDesignMaxFanout(float max_fanout) override;
  std::vector<MasterId> equivMasters(MasterId master) const override;
  uint32_t cmosSeriesStackDepth(MasterId master) const override;
  double cellLeakagePowerW(MasterId master) const override;
  double masterLibertyArea(MasterId master) const override;
  bool isMasterBuffer(MasterId master) const override;
  bool isMasterInverter(MasterId master) const override;
  bool isMasterSequential(MasterId master) const override;
  bool isMasterClockGating(MasterId master) const override;
  bool isMasterThreeState(MasterId master) const override;
  bool isPinThreeState(PinId pin) const override;
  bool isMasterMacro(MasterId master) const override;
  float masterPinCap(MasterId master, std::string_view term_name, CornerMode mode,
                     RiseFall rf) const override;
  float masterDriveResistance(MasterId master, CornerMode mode) const override;
  float masterMaxCap(MasterId master, std::string_view out_term) const override;
  float masterMaxSlew(MasterId master, std::string_view term_name) const override;
  std::string masterLibraryName(MasterId master) const override;
  CellArcPrediction predictCellArc(MasterId master, std::string_view in_term,
                                   std::string_view out_term, float load_cap_f,
                                   float in_slew_s, CornerMode mode,
                                   RiseFall out_rf) const override;
  std::vector<LogicTermToken> masterOutputFunction(MasterId master,
                                                   std::string_view out_term) const override;
  std::vector<CellArcNldm> masterNldmArcs(MasterId master, CornerMode mode) const override;
  void setPropagatedClock(bool propagated) override;
  bool isPropagatedClock() const override;
  void setClockLatencyOffset(PinId clk_pin, float delta_s) override;
  void clearClockLatencyOffsets() override;
  float clockCpprCredit(PinId launch_clk_pin, PinId capture_clk_pin, CornerMode mode,
                        RiseFall rf) const override;
  void setNetRcTree(const NetRcTree& tree) override;
  void setNetRcTreeForCorner(CornerMode mode, const NetRcTree& tree) override;
  void clearNetParasitics(NetId net) override;
  bool hasNetRcTree(NetId net) const override;

  bool isClockNetEffectiveForCorner(NetId nid, int m) const {
    return nid != kInvalidId && design.isNetAlive(nid) &&
           (design.isClockNet(nid) || propagated_clock_nets[m].contains(nid));
  }

  bool isClockNetEffective(NetId nid) const {
    return isClockNetEffectiveForCorner(nid, 0) || isClockNetEffectiveForCorner(nid, 1);
  }

  bool isClockNetEffectiveBoth(NetId nid) const {
    return isClockNetEffectiveForCorner(nid, 0) && isClockNetEffectiveForCorner(nid, 1);
  }

  static inline float applyDerateFactor(float nominal_s, double scale) {
    if (scale == 1.0 || !std::isfinite(nominal_s)) return nominal_s;
    const double d = static_cast<double>(nominal_s);
    return static_cast<float>(d + (scale - 1.0) * std::abs(d));
  }

  double dataDerateFactor(int m, int rf_i, ista::DerateDelay kind,
                          InstId iid = kInvalidId, MasterId mid = kInvalidId,
                          NetId nid = kInvalidId) const {
    if (!max_db) return 1.0;
    const auto& derates = max_db->sdc().timingDerates();
    if (derates.entries().empty()) return 1.0;
    const auto am = (m == 0) ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
    const auto tr = (rf_i == 0) ? ista::TransType::kRise : ista::TransType::kFall;
    ista::DerateContext ctx{};
    if (kind == ista::DerateDelay::kNet) {
      if (nid != kInvalidId && design.isNetAlive(nid)) ctx.net = design.netName(nid);
    } else {
      if (iid != kInvalidId && design.isInstAlive(iid)) ctx.instance = design.instName(iid);
      if (mid != kInvalidId) ctx.lib_cell = std::string(design.masterName(mid));
    }
    return derates.factor(am, /*clock_path=*/false, tr, kind, ctx);
  }

  // EventBus listener hooks (defined in IstaIncEngine.cpp)
  void onMasterChanged(InstId inst, MasterId old_master, MasterId new_master) override;
  void onInstMoved(InstId inst, PointDbu old_loc, Orient old_ori,
                   PointDbu new_loc, Orient new_ori) override;
  void onInstCreated(InstId inst, MasterId master) override;
  void onInstDestroyed(InstId inst) override;
  void onNetCreated(NetId net) override;
  void onNetDestroyed(NetId net) override;
  void onPinConnected(PinId pin, NetId net) override;
  void onPinDisconnected(PinId pin, NetId net) override;
  void onFullResync() override;

  // Model loader & SDC sync (defined in IstaIncModelLoader.cpp)
  void initFreshPinState(PinId pid);
  void ensureSlotCapacities();
  void syncPinMasterState(PinId pid);
  static bool populateArcLanesFromCell(const ista::LibertyCell& cell, MasterModel& mm,
                                       const ista::LibertyCell& max_cell,
                                       const std::map<std::string, PinDir>* min_terms);
  static std::string buildCanonicalEquivSignature(const ista::LibertyCell& cell,
                                                  const ista::LibertyCell* min_cell, const MasterModel& mm);
  static float estimateDriveResFromModel(const MasterModel& mm, int corner);
  void buildMasterModels();
  std::optional<bool> liveCaseValue(InstId iid, std::string_view port) const;
  bool isVariantEnabled(InstId iid, const ista::LogicExpression& cond) const;
  void pullSdcAndAuthoritativeBoundaries();
  std::string fullPinName(PinId pin) const;
  using IoPins = std::unordered_map<std::string_view, PinId>;
  IoPins indexIoPins() const;
  void captureAuthoritativeSupplyTies();
  void rebuildLiveCaseValues(const IoPins& ports);
  PinId resolveSdcPin(const IoPins& ports, std::string_view name) const;
  void rebuildThroughIndex();
  TagId advanceTag(TagId tag, PinId pin, RiseFall rf, PinId src);
  std::pair<float, float> clockTiming(const ClockEdge& edge, int m, bool capture) const;
  void summarizeRequired(PinState& ps);
  bool evalPinRequired(PinId pin);
  bool loadMinCornerLibertyImpl(const std::vector<std::string>& min_lib_paths);

  // Delay & RC & Check kernels reusing real iSTA calculators (defined in IstaIncDelayKernel.cpp)
  float getPinInputCap(PinId pid, int m, int r) const;
  void ensureNetRcEvaluated(NetId nid, int m, int r, float drv_slew_hint_s = 30e-12f);
  CellArcPrediction evalCellArcDirect(const CellArcModel& cam, float cap_f, float in_slew_s,
                                      CornerMode mode, RiseFall out_rf,
                                      std::optional<RiseFall> forced_in_rf = std::nullopt) const;
  CellArcPrediction evalCellArcModel(const MasterModel& mm, const std::string& in_term,
                                     const std::string& out_term, float cap_f, float in_slew_s,
                                     CornerMode mode, RiseFall out_rf,
                                     std::optional<RiseFall> forced_in_rf = std::nullopt) const;
  DmpArcEvalResult evalCellArcWithDmpDirect(
      const CellArcModel& cam, NetId out_net, float in_slew_s, CornerMode mode, RiseFall out_rf,
      std::optional<RiseFall> forced_in_rf = std::nullopt, InstId iid = kInvalidId) const;
  DmpArcEvalResult evalCellArcWithDmp(const MasterModel& mm, const std::string& in_term,
                                      const std::string& out_term, NetId out_net, float in_slew_s,
                                      CornerMode mode, RiseFall out_rf,
                                      std::optional<RiseFall> forced_in_rf = std::nullopt, InstId iid = kInvalidId) const;
  std::pair<float, float> evalWireReceiverResponse(NetId nid, PinId sink_pin, int m, int r,
                                                   float drv_slew_s,
                                                   const ista::TimingArc* driver_arc = nullptr);
  float evalEndpointCheckSec(const MasterModel& mm, const std::string& data_term,
                             bool is_hold, bool is_async_endpoint, RiseFall clk_rf,
                             RiseFall data_rf, float clk_slew_s, float data_slew_s,
                             int corner_m, std::string_view clock_term = {},
                             std::optional<ista::TimingCheckType> exact_type = std::nullopt,
                             std::string_view capture_clock = {}, InstId iid = kInvalidId) const;
  void evalEndpointRequired(PinId ep);

  // Clock tree, CPPR, topology, propagation & TrialScope (defined in IstaIncPropagator.cpp)
  std::pair<PinId, int> findClockLca(PinId a, int ra, PinId b, int rb, int m) const;
  float computeClockCpprCredit(PinId launch_ck, int launch_rf, PinId capture_ck, int capture_rf, int corner_m) const;
  void propagateClockTree();
  bool activeDataArc(const MasterModel& mm, const CellArcModel& arc, PinId out, int m) const {
    return !mm.is_clock_gating_corner[m] && mm.isDataArc(arc, m) &&
           !(out < pin_states.size() && pin_states[out].is_startpoint_corner[m]);
  }
  bool activeGateClockArc(const MasterModel& mm, const CellArcModel& arc, PinId out, int m) const {
    return propagated_clock && mm.isGateClockArc(arc, m) && !isClockNetEffectiveForCorner(design.pinNet(out), m);
  }
  void rebuildTopology();
  bool evalPinForward(PinId pid);
  void runFullPropagation();
  void runIncrementalUpdate();
  void refreshPinSlewViol(PinId pid);
  void refreshNetDrvViol(NetId nid);
  void rebuildDrvViolSets();
  void recomputeGlobalMetrics();
  void rebuildAll();
  uint64_t beginTrialScopeImpl(std::span<const InstId> seed_insts);
  TimingMetrics evaluateTrialScopeImpl(uint64_t scope_id);
  void endTrialScopeImpl(uint64_t scope_id);
};

}  // namespace ieco
