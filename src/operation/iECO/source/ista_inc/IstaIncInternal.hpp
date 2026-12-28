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
#include <string>
#include <string_view>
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
#include "sdc/Sdc.hpp"
#include "sdc/TimingDerates.hpp"

namespace ieco {

namespace ista_inc_detail {

constexpr float kPosInf = std::numeric_limits<float>::infinity();
constexpr float kNegInf = -std::numeric_limits<float>::infinity();
constexpr double kConvergeEpsS = 1e-15;  // 0.001 ps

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

uint32_t computeStackDepthFromExpr(const ista::LogicExpression& expr);
std::string buildCanonicalEquivSignature(const ista::LibertyCell& cell);

}  // namespace ista_inc_detail

// ============================================================================
// IstaIncBackend — Dual-Corner Incremental STA Reusing Real iSTA Calculators
// ============================================================================
struct IstaIncBackend final : public ITimingBackend, public DesignEventListener {
  struct ArcTablePair {
    ista::TimingArc* raw_arc = nullptr;  // Non-owning ptr into max_db or min_lib LibertyCell
    ista::TimingArcSense sense = ista::TimingArcSense::kPositive;
    bool has_delay[2] = {false, false};
    bool has_slew[2] = {false, false};
    ista::TimingTable delay_tbl[2];
    ista::TimingTable slew_tbl[2];
    double time_scale = 1.0;
    double cap_scale = 1.0;
    double slew_derate = 1.0;
    double slew_span_rise = 0.4;
    double slew_span_fall = 0.4;
  };

  struct CellArcModel {
    std::string in_term;
    std::string out_term;
    bool is_clock_arc = false;
    std::vector<ArcTablePair> lanes[2];  // [0]=kLate/kMax, [1]=kEarly/kMin
  };

  struct PortModel {
    std::string name;
    bool is_input = false;
    bool is_output = false;
    bool is_clock = false;
    float cap_f[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};  // [mode][rf]
    float max_slew_s = ista_inc_detail::kPosInf;
    float max_cap_f = ista_inc_detail::kPosInf;
    float max_fanout = ista_inc_detail::kPosInf;
    float fanout_load = 1.0f;
    std::vector<LogicTermToken> func_tokens;
  };

  struct MasterModel {
    bool valid = false;
    bool is_sequential = false;
    bool is_clock_gating = false;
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
    std::unordered_set<std::string> check_data_ports;
    std::unordered_set<std::string> async_check_data_ports;
    std::vector<CellArcModel> arcs;
    // Live iSTA TimingCheckArc pointers for exact 2D CheckDelayCalculator evaluation
    std::vector<ista::TimingCheckArc*> check_arcs[2];  // [0]=max_lib, [1]=min_lib
  };

  struct PinState {
    float arrival[2][2] = {{ista_inc_detail::kNegInf, ista_inc_detail::kNegInf},
                           {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf}};
    float slew[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float required[2][2] = {{ista_inc_detail::kPosInf, ista_inc_detail::kPosInf},
                            {ista_inc_detail::kNegInf, ista_inc_detail::kNegInf}};
    PinId pred_pin[2][2] = {{kInvalidId, kInvalidId}, {kInvalidId, kInvalidId}};
    PinId launch_clk_pin[2][2] = {{kInvalidId, kInvalidId}, {kInvalidId, kInvalidId}};
    float elmore_s[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float wire_delay_s[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float ext_load_f[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float launch_arrival[2][2] = {{ista_inc_detail::kNegInf, ista_inc_detail::kNegInf},
                                  {ista_inc_detail::kPosInf, ista_inc_detail::kPosInf}};
    float launch_slew[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float endpoint_required[2][2] = {{ista_inc_detail::kPosInf, ista_inc_detail::kPosInf},
                                     {ista_inc_detail::kNegInf, ista_inc_detail::kNegInf}};
    float launch_edge_offset_s = 0.0f;
    // Endpoint capture base (excluding live 2D CheckDelayCalculator margin and clock latency)
    float capture_req_no_check_s[2] = {0.0f, 0.0f};
    float hold_req_no_check_s[2] = {0.0f, 0.0f};
    float cap_clk_lat_late_s = 0.0f;
    float cap_clk_lat_early_s = 0.0f;
    float cap_clk_slew_late_s = 20e-12f;
    float cap_clk_slew_early_s = 20e-12f;
    PinId capture_clk_pin = kInvalidId;
    PinId startpoint_clk_pin = kInvalidId;
    float max_slew_s = ista_inc_detail::kPosInf;
    float max_cap_f = ista_inc_detail::kPosInf;
    float max_fanout = ista_inc_detail::kPosInf;
    float sdc_max_slew_s = ista_inc_detail::kPosInf;
    float sdc_max_cap_f = ista_inc_detail::kPosInf;
    float sdc_max_fanout = ista_inc_detail::kPosInf;
    MasterId last_limit_master = kInvalidId;
    MasterId last_chk_master = kInvalidId;
    float last_chk_clk_slew[2] = {-1.0f, -1.0f};
    float last_chk_data_slew[2][2] = {{-1.0f, -1.0f}, {-1.0f, -1.0f}};
    float cached_setup_chk[2] = {0.0f, 0.0f};
    float cached_hold_chk[2] = {0.0f, 0.0f};
    float clk_latency_offset_s = 0.0f;
    int32_t level = 0;
    bool has_capture_req_base = false;
    bool has_hold_req_base = false;
    bool is_async_check_endpoint = false;
    bool is_startpoint = false;
    bool is_endpoint = false;
    bool is_clock = false;
  };

  struct ClockNodeState {
    // Same-corner late/early clock arrivals for OCV + exact LCA CPPR:
    // [corner 0=setup/max_lib, 1=hold/min_lib][rf 0=R, 1=F]
    float arr_late[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float arr_early[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float slew[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float period_s = 0.0f;
    float setup_unc_s = 0.0f;
    float hold_unc_s = 0.0f;
    PinId parent_pin = kInvalidId;
    int32_t depth = 0;
    bool valid = false;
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
    MasterId master = kInvalidId;
    PointDbu loc{};
  };

  struct TrialSandboxFrame {
    uint64_t scope_id = 0;
    std::vector<PinId> cone_pins;
    std::vector<PinId> boundary_pins;
    std::unordered_set<PinId> cone_set;
    std::unordered_set<PinId> boundary_set;
    std::vector<std::pair<PinId, PinState>> saved_states;
    std::vector<std::pair<PinId, NetId>> saved_pin_nets;
    std::unordered_set<PinId> saved_pin_set;
    std::vector<SavedInstSnapshot> saved_insts;
    std::unordered_set<InstId> saved_inst_set;
    std::vector<std::pair<NetId, NetTimingCache>> saved_net_caches;
    std::unordered_set<NetId> saved_net_cache_set;
    size_t orig_pin_state_size = 0;
    size_t orig_net_cache_size = 0;
    TimingMetrics saved_metrics;
    bool saved_topo_dirty = false;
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
  bool topo_dirty = true;
  bool topo_order_stale = false;
  bool metrics_dirty = true;

  float primary_clk_period_s = 0.0f;
  float design_max_slew_s = ista_inc_detail::kPosInf;
  float design_max_cap_f = ista_inc_detail::kPosInf;
  float design_max_fanout = ista_inc_detail::kPosInf;
  float override_max_fanout = ista_inc_detail::kPosInf;
  float default_in_slew_s = 20e-12f;  // 20ps fallback if unconstrained
  float rc_slew_factor = 2.1972f;     // ln(upper/lower) / slew_derate
  std::unordered_set<NetId> propagated_clock_nets;

  std::vector<MasterModel> master_models;
  std::unordered_map<std::string, std::vector<MasterId>> equiv_groups;

  std::vector<PinState> pin_states;
  std::vector<ClockNodeState> clk_nodes;
  std::vector<NetTimingCache> net_caches;
  std::vector<PinId> topo_order;
  std::vector<PinId> endpoints;
  std::vector<PinId> startpoints;

  std::unordered_set<NetId> dirty_nets;
  std::unordered_set<InstId> dirty_insts;
  std::unordered_set<PinId> slew_viol_pins;
  std::unordered_set<NetId> cap_viol_nets;
  std::unordered_set<NetId> fo_viol_nets;
  bool drv_sets_dirty = true;
  TimingMetrics cached_metrics;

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
  float pinArrival(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinRequired(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinSlack(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinWorstSlack(PinId pin, CornerMode mode) const override;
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

  bool isClockNetEffective(NetId nid) const {
    return nid != kInvalidId &&
           (design.isClockNet(nid) || propagated_clock_nets.contains(nid));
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
  static void populateArcLanesFromCell(const ista::LibertyCell& cell, MasterModel& mm,
                                       bool only_min_corner);
  static float estimateDriveResFromModel(const MasterModel& mm, int corner);
  void buildMasterModels();
  void pullSdcAndAuthoritativeBoundaries();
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
      std::optional<RiseFall> forced_in_rf = std::nullopt) const;
  DmpArcEvalResult evalCellArcWithDmp(const MasterModel& mm, const std::string& in_term,
                                      const std::string& out_term, NetId out_net, float in_slew_s,
                                      CornerMode mode, RiseFall out_rf,
                                      std::optional<RiseFall> forced_in_rf = std::nullopt) const;
  std::pair<float, float> evalWireReceiverResponse(NetId nid, PinId sink_pin, int m, int r,
                                                   float drv_slew_s);
  float evalEndpointCheckSec(const MasterModel& mm, const std::string& data_term,
                             bool is_hold, bool is_async_endpoint, RiseFall clk_rf,
                             RiseFall data_rf, float clk_slew_s, float data_slew_s,
                             int corner_m) const;
  bool evalEndpointRequired(PinId ep);

  // Clock tree, CPPR, topology, propagation & TrialScope (defined in IstaIncPropagator.cpp)
  PinId findClockLca(PinId ck_a, PinId ck_b) const;
  float computeClockCpprCredit(PinId launch_ck, PinId capture_ck, int corner_m, int erf) const;
  void propagateClockTree();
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
