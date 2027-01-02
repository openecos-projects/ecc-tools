// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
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

#include "sta/ConcreteNetwork.hh"
#include "sta/Delay.hh"
#include "sta/EquivCells.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Parasitics.hh"
#include "sta/Report.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"

struct Tcl_Interp;

namespace ieco {

namespace opensta_detail {

constexpr float kPosInf = std::numeric_limits<float>::infinity();
constexpr float kNegInf = -std::numeric_limits<float>::infinity();
constexpr float kStaInfThresh = 1e20f;

inline int modeIdx(CornerMode m) { return m == CornerMode::kLate ? 0 : 1; }
inline int rfIdx(RiseFall rf) { return rf == RiseFall::kRise ? 0 : 1; }

inline const sta::MinMax* toStaMinMax(CornerMode m) {
  return (m == CornerMode::kLate) ? sta::MinMax::max() : sta::MinMax::min();
}

inline const sta::RiseFall* toStaRf(RiseFall rf) {
  return (rf == RiseFall::kRise) ? sta::RiseFall::rise() : sta::RiseFall::fall();
}

inline const sta::RiseFallBoth* toStaRfBoth(RiseFall rf) {
  return (rf == RiseFall::kRise) ? sta::RiseFallBoth::rise() : sta::RiseFallBoth::fall();
}

inline bool isStaFinite(float v) { return std::isfinite(v) && std::abs(v) < kStaInfThresh; }

/// Convert a flat DEF/DesignView name (e.g. "u_core/u_reg[0]" or "u_core\/u_reg\[0\]")
/// to OpenSTA ConcreteNetwork's canonical escaped flat name ("u_core\/u_reg\[0\]") so
/// SdcNetwork::parsePath and SPEF reader match flat hierarchical/bus names identically to dbNetwork.
std::string toStaFlatEscapedName(std::string_view raw_name);

}  // namespace opensta_detail

/// Quiet stderr-only Report for embedded OpenSTA so stdout is never polluted.
class IecoStaReport final : public sta::Report {
 public:
  IecoStaReport() = default;
  void setVerbose(bool v) { verbose_ = v; }

 protected:
  size_t printConsole(const char* buffer, size_t length) override;

 private:
  bool verbose_ = false;
};

/// Thin Sta subclass installing IecoStaReport.
class IecoSta final : public sta::Sta {
 public:
  IecoSta() = default;
  ~IecoSta() override = default;

  // Match Sta::slack's level-bounded update for a non-cached pin query.
  using sta::Sta::findRequired;
  using sta::Sta::idealClockMode;

  IecoStaReport* iecoReport() const { return ieco_report_; }

 protected:
  void makeReport() override;

 private:
  IecoStaReport* ieco_report_ = nullptr;
};

/// Standalone OpenSTA timing backend implementing ITimingBackend directly over DesignView.
class OpenStaIncBackend final : public ITimingBackend, public DesignEventListener {
 public:
  OpenStaIncBackend(DesignView& design, EventBus& bus);
  ~OpenStaIncBackend() override;

  TimingBackendKind kind() const override { return TimingBackendKind::kOpenSta; }

  // --- Lifecycle ---
  bool attachFromOpenSta(const OpenStaAttachConfig& config) override;
  bool loadMinCornerLiberty(const std::vector<std::string>& min_lib_paths) override;
  bool readSpef(std::string_view spef_path, CornerMode mode) override;
  void setThreadCount(int thread_count) override;
  void detach() override { detachInternal(/*preserve_owner_slot=*/false); }
  bool isAttached() const override { return attached_; }
  bool hasDualCorner() const override { return dual_corner_; }
  void syncFromAuthoritativeSta() override;

  // --- Incremental Updates ---
  void markDirtyNet(NetId net) override;
  void markDirtyInst(InstId inst) override;
  void updateIncremental() override;
  void reconcileReclaimedSlots() override;
  void rebuildAllDrvSets() override;

  // --- TrialScope ---
  uint64_t beginTrialScope(std::span<const InstId> seed_insts) override;
  TimingMetrics evaluateTrialScope(uint64_t scope_id) override;
  TrialTimingResult evaluateTrialScopeDetailed(uint64_t scope_id,
                                               TrialAccuracy accuracy) override;
  void commitTrialScope(uint64_t scope_id) override;
  void endTrialScope(uint64_t scope_id) override;

  // --- Pin & Global Timing Queries ---
  TimingMetrics globalMetrics() const override;
  TrialTimingResult globalMetricsDetailed() const override;
  TimingGroupMetrics groupMetrics() const override;
  float pinArrival(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinRequired(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinSlack(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinWorstSlack(PinId pin, CornerMode mode) const override;
  float endpointWorstSlack(PinId pin, CornerMode mode) const override;
  PinPathTiming pinWorstPathTiming(PinId pin, CornerMode mode) const override;
  float pinSlew(PinId pin, CornerMode mode, RiseFall rf) const override;
  float pinMaxSlewLimit(PinId pin) const override;
  float pinMaxCapLimit(PinId pin) const override;
  float pinMaxFanoutLimit(PinId pin) const override;
  float pinFanoutLoad(PinId pin) const override;
  float pinInputCap(PinId pin, CornerMode mode, RiseFall rf) const override;
  float netTotalCap(NetId net, CornerMode mode) const override;
  float elmoreDelay(PinId sink_pin, CornerMode mode, RiseFall rf) const override;
  std::vector<PathEndSummary> findPathEnds(CornerMode mode, uint32_t max_paths) const override;
  std::vector<SetupDataPath> findSetupDataPaths(uint32_t max_paths,
                                                bool include_non_violating) const override;
  void ensureRequiredsReady() const override;
  std::vector<PinId> allEndpointPins() const override;
  MeasuredEndpointPins measuredEndpointPins() const override;
  TaggedSnapshot collectTaggedChecks(std::span<const PinId> pins,
                                     bool include_all_endpoints) const override;
  std::vector<TimingFaninArc> pinFaninArcs(PinId pin, CornerMode mode) const override;
  uint32_t pinClockDomainId(PinId pin, CornerMode mode) const override;
  bool isEndpointPin(PinId pin) const override;
  bool isStartpointPin(PinId pin) const override;
  bool isClockPin(PinId pin) const override;
  bool isClockPin(PinId pin, CornerMode mode) const override;
  bool isClockNet(NetId net) const override;

  // --- Design / Clock Constraint Queries ---
  float primaryClockPeriod() const override;
  float designMaxSlewLimit() const override;
  float designMaxCapLimit() const override;
  float designMaxFanoutLimit() const override;
  void setDesignMaxFanout(float max_fanout) override;

  // --- Liberty Equivalence, Power & Cell Modeling Queries ---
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
  std::vector<CellArcNldm> masterNldmArcSets(MasterId master, CornerMode mode) const override;
  std::vector<CellArcNldm> masterNldmArcs(MasterId master, CornerMode mode) const override;

  // --- Clock / Useful Skew / Parasitic Hooks ---
  void setPropagatedClock(bool propagated) override;
  bool isPropagatedClock() const override { return propagated_clock_; }
  void setClockLatencyOffset(PinId clk_pin, float delta_s) override;
  void setClockLatencyOffsets(std::span<const std::pair<PinId, float>> offsets) override;
  void clearClockLatencyOffsets() override;
  float clockCpprCredit(PinId launch_clk_pin, PinId capture_clk_pin, CornerMode mode,
                        RiseFall rf) const override;
  void setNetRcTree(const NetRcTree& tree) override;
  void setNetRcTreeForCorner(CornerMode mode, const NetRcTree& tree) override;
  void clearNetParasitics(NetId net) override;
  bool hasNetRcTree(NetId net) const override;

  // --- EventBus Listener Hooks (OpenStaNetworkBridge.cpp) ---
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

 private:
  struct SavedPiElmoreEntry {
    PinId drvr_pin = kInvalidId;
    int rf_idx = 0;  // 0=rise, 1=fall
    int mm_idx = 0;  // 0=max, 1=min
    float c2 = 0.0f;
    float rpi = 0.0f;
    float c1 = 0.0f;
    bool is_reduced = false;
    std::vector<std::pair<PinId, float>> load_elmores;
  };

  struct SavedPiElmoreNet {
    std::vector<SavedPiElmoreEntry> entries;
  };

  // Unlike an explicit NetRcTree, SPEF can include pin caps and coupling devices.
  struct SavedSpefNetwork {
    struct Node {
      PinId pin;
      uint32_t subnode;
      float ground_cap;
    };
    struct Device {
      uint32_t id, u, v;
      float value;
    };
    bool includes_pin_caps = false;
    std::vector<Node> nodes;
    std::unordered_map<uint32_t, std::string> external_nets;
    std::vector<Device> resistors;
    std::vector<Device> capacitors;
  };
  struct SavedRcSnapshot {
    std::shared_ptr<const NetRcTree> rc[2];
    std::shared_ptr<const SavedPiElmoreNet> pi_elmore[2];
    bool has_rc[2] = {false, false};
    bool was_dirty[2] = {false, false};
    std::shared_ptr<const SavedSpefNetwork> spef_net_rc[2];
    std::vector<SavedPiElmoreEntry> spef_pi_elmore[2];
  };

  struct SoftReplacedInstRec {
    sta::Instance* orig_sinst = nullptr;
    MasterId orig_mid = kInvalidId;
    std::vector<PinId> orig_pins;
  };

  struct SeedPose {
    InstId iid = kInvalidId;
    PointDbu loc{};
    Orient ori = Orient::kN;
    bool valid = false;
  };

  struct InstGeomSnap {
    PointDbu loc;
    Orient orient = Orient::kN;
  };

  struct FastEquivSwapRec {
    InstId iid = kInvalidId;
    sta::Instance* sinst = nullptr;
    MasterId orig_mid = kInvalidId;
    sta::Cell* orig_cell = nullptr;
    sta::LibertyCell* orig_lcell = nullptr;
  };

  struct SavedVertexSlew {
    sta::Vertex* v = nullptr;
    std::vector<sta::Slew> slews;
  };

  struct SavedEdgeDelay {
    sta::Edge* edge = nullptr;
    bool is_wire = false;
    std::vector<sta::ArcDelay> delays;
  };

  struct SavedPinSlewState {
    bool viol = false;
    std::array<float, 2> late_slew = {opensta_detail::kNegInf, opensta_detail::kNegInf};
  };

  struct TrialFrame {
    uint64_t synced_topo_seq = 0;
    uint64_t scope_id = 0;
    uint64_t orig_tx_id = 0;
    uint64_t orig_last_ended_tx_id = 0;
    std::vector<InstId> seed_insts;
    std::vector<SeedPose> seed_poses;
    std::unordered_set<InstId> touched_insts;
    std::unordered_set<NetId> touched_nets;
    std::unordered_set<NetId> speculative_elmore_nets;
    std::unordered_map<NetId, SavedRcSnapshot> saved_rc;
    std::unordered_map<PinId, SavedPinSlewState> saved_slew_viol;
    std::unordered_map<NetId, bool> saved_cap_viol;
    std::unordered_map<NetId, bool> saved_fo_viol;
    std::vector<PinId> dcalc_drvr_pins;
    std::unordered_set<PinId> snapped_phase2_drvr_pins;
    std::vector<PinId> seq_check_endpoint_pins;
    std::vector<PinId> trial_recomputed_ep_pins;
    std::unordered_set<InstId> soft_deleted_insts;
    std::unordered_map<InstId, SoftReplacedInstRec> soft_replaced_insts;
    std::vector<FastEquivSwapRec> fast_equiv_swaps;
    std::vector<SavedVertexSlew> saved_vertex_slews;
    std::vector<SavedEdgeDelay> saved_edge_delays;
    std::unordered_map<PinId, std::array<std::array<float, 2>, 2>> local_pin_arr;
    std::unordered_map<PinId, std::array<std::array<float, 2>, 2>> local_pin_req;
    std::unordered_map<PinId, std::array<std::array<PinPathTiming, 2>, 2>> local_pin_worst;
    std::unordered_map<sta::Vertex*, std::array<std::array<float, 2>, 2>> saved_reg_clk_q_delay;
    std::unordered_map<InstId, std::pair<PointDbu, Orient>> saved_inst_loc;
    size_t orig_inst_slots = 0;
    size_t orig_net_slots = 0;
    size_t orig_pin_slots = 0;
    uint64_t start_tx_id = 0;
    size_t start_tx_cmd_count = 0;
    uint64_t start_commit_count = 0;
    uint64_t start_rollback_count = 0;
    std::unordered_map<InstId, InstGeomSnap> start_inst_geom;
    std::unordered_map<InstId, InstGeomSnap> trial_inst_geom;
    TimingMetrics saved_metrics;
    bool had_structural_mutation = false;
    bool structural_preamble_dirty = false;
    bool had_design_diff_at_eval = false;
    bool explicitly_committed = false;
    bool allow_seq_launch_delta = false;
    bool requires_full_timing = false;
    bool used_local_eval = false;
    bool used_full_drv = false;
    bool saved_rc_invalidated = false;
    bool graph_snapshot_valid = false;
    bool sta_mutated_in_trial = false;
    bool genclk_invalidated = false;
    bool any_design_mutated_in_trial = false;
    bool had_topology_or_master_mutation = false;
    uint32_t eval_count = 0;
  };

  struct LocalTagKey {
    const sta::Tag* rep = nullptr;
    const sta::ClockEdge* clk_edge = nullptr;
    bool is_segment_start = false;
    bool is_gen_clk_src = false;
  };
  struct LocalInEdge {
    sta::Vertex* from_v = nullptr;
    sta::Edge* edge = nullptr;
    int from_idx = -1;  // >=0: local_verts[from_idx]; <0: ext_entries[-1 - from_idx]
  };
  struct LocalOutEdge {
    sta::Edge* edge = nullptr;
    size_t to_idx = 0;
  };
  struct RfPair {
    float rf[2];
  };
  struct LocalEvalScratch {
    using CornerRf = std::array<std::array<float, 2>, 2>;
    std::vector<sta::Vertex*> local_drvrs;
    std::vector<sta::Vertex*> phase2_drvrs;
    std::vector<sta::Vertex*> all_dcalc_drvrs;
    std::vector<PinId> slew_changed_eps;
    std::vector<std::pair<sta::Vertex*, std::array<float, 4>>> pre_load_slews;
    std::vector<sta::Vertex*> local_verts;
    std::vector<CornerRf> base_arr;
    std::vector<CornerRf> base_req;
    std::vector<CornerRf> new_arr;
    std::vector<CornerRf> new_req;
    std::vector<uint8_t> is_exit;
    std::vector<std::pair<sta::Edge*, size_t>> local_outs;

    // Reusable flat scratch buffers for exact per-tag / CRPR local propagation
    std::array<std::vector<LocalTagKey>, 2> keys;
    std::vector<uint8_t> is_start;
    std::vector<uint8_t> is_seq_delta;
    std::vector<CornerRf> seq_deltas;
    std::vector<uint8_t> is_exit_t;
    std::vector<size_t> in_edge_off;
    std::vector<LocalInEdge> in_edges_flat;
    std::vector<size_t> out_edge_off;
    std::vector<LocalOutEdge> out_edges_flat;
    std::unordered_map<sta::Vertex*, int> ext_entry_idx;
    std::vector<sta::Vertex*> ext_entries;
    std::array<std::vector<RfPair>, 2> k_base_arr;
    std::array<std::vector<RfPair>, 2> k_base_req;
    std::array<std::vector<RfPair>, 2> k_new_arr;
    std::array<std::vector<RfPair>, 2> k_new_req;
    std::array<std::vector<RfPair>, 2> k_bias;
    std::array<std::vector<RfPair>, 2> k_base_slk;
    std::array<std::vector<RfPair>, 2> ext_k_arr;
  };

  struct MasterCache {
    sta::LibertyCell* link_cell = nullptr;
    sta::LibertyCell* lib_cell[2] = {nullptr, nullptr};  // [0]=late/typ, [1]=early/min
    uint32_t stack_depth = 1;
    double leakage_w = 0.0;
    double lib_area = 0.0;
    bool is_buffer = false;
    bool is_inverter = false;
    bool is_sequential = false;
    bool is_clock_gating = false;
    bool is_three_state = false;
    bool is_macro = false;
    float drive_res_ohm[2] = {0.0f, 0.0f};
    std::string lib_name;
    std::vector<std::string> three_state_ports;
    std::vector<std::string> check_sig;
    std::vector<MasterId> equiv_masters;
  };

  // Global Tcl/Sta singleton guard for OpenSTA SWIG commands & Sta::sta() hooks.
  struct ScopedStaTcl {
    std::unique_lock<std::recursive_mutex> lock;
    sta::Sta* prev_sta = nullptr;
    ScopedStaTcl(sta::Sta* target);
    ~ScopedStaTcl();
  };

  static std::recursive_mutex& staGlobalMutex();
  static void ensureOpenStaProcessInit();

  // --- Network Bridge Helpers (OpenStaNetworkBridge.cpp) ---
  void ensureSlotCapacities();
  void trimReclaimedTailSlots();
  sta::Instance* buildConcreteNetworkFromDesign(std::string_view top_cell_name);
  void bindInstancePins(InstId iid, sta::Instance* sta_inst);
  void unbindInstancePins(InstId iid);
  bool isExplicitLinkLiveInstValid(InstId iid) const;
  bool validateLiveInstOrDetach(InstId iid);
  bool syncDesignDeltaToSta(const std::unordered_set<InstId>& extra_insts,
                            const std::unordered_set<NetId>& extra_nets,
                            bool record_in_trial, bool allow_fast_swap = true);
  void syncAllDirtyParasiticsToSta(const std::unordered_set<NetId>& extra_nets,
                                   std::unordered_set<NetId>& rc_changed_nets);
  void applyNetRcTreeToParasitics(NetId nid, int corner_idx, sta::Parasitics* parasitics);
  void materializeSpefNetIfNeeded(NetId nid);
  void ensureSeparateEarlyParasitics();
  void invalidateStaNet(NetId nid, bool delete_reduced);
  void invalidateCachedElmore(NetId nid);
  bool applyFastEquivSwapInPlace(InstId iid, sta::Instance* sinst, MasterId target_mid,
                                 sta::Cell* target_cell, sta::LibertyCell* target_lcell,
                                 bool invalidate_small_input_pi);
  void commitFastEquivSwapInvalidations(const TrialFrame& frame);

  // --- Cell Modeling Helpers (OpenStaCellModels.cpp) ---
  static bool isLinkCellCompatible(const sta::LibertyCell* link_cell, const sta::LibertyCell* corner_cell);
  void buildMasterCaches();
  void syncMasterMetadataToDesign();
  sta::LibertyCell* linkCell(MasterId mid) const {
    return mid < master_caches_.size() ? master_caches_[mid].link_cell : nullptr;
  }
  sta::LibertyCell* resolveMasterLibertyCell(MasterId mid, int corner_idx) const;

  // --- Engine & Analysis Helpers (OpenStaIncBackend.cpp) ---
  bool evalTclCommand(const std::string& cmd, std::string* err_out = nullptr);
  void pullDesignLimitsAndClocks();
  bool detectGeneratedClocks() const;
  bool isClockDefinitionPin(const sta::Pin* pin) const;
  bool instOwnsClockDefinitionPin(const sta::Instance* inst) const;
  bool instHasPinClockAnnotation(const sta::Instance* inst) const;
  bool instHasPinnedSdcLatency(const sta::Instance* inst) const;
  void removeClocksReferencingInst(sta::Instance* inst) noexcept;
  void retireStaInstance(sta::Instance* inst) noexcept;
  std::string makeUniqueStaChildName(const std::string& base);
  SavedRcSnapshot captureTrialRcSnapshot(NetId nid) const;
  void captureCornerSpef(NetId nid, int corner_idx, sta::Parasitics* parasitics, SavedRcSnapshot& snap) const;
  void restoreSpefSnapshotToParasitics(NetId nid, int corner_idx, const SavedRcSnapshot& snap,
                                       sta::Parasitics* parasitics);
  void rebuildGenclkProtectionCache();
  void refreshGeneratedClockMastersAndWaveforms();
  bool pinTouchesGenclks(const sta::Pin* pin) const;
  bool pinAffectsPropagatedGenclkLoadCap(const sta::Pin* pin) const;
  bool instTouchesGenclks(const sta::Instance* inst) const;
  bool instAffectsPropagatedGenclk(const sta::Instance* inst) const;
  bool netTouchesGenclks(const sta::Net* net) const;
  void invalidateGenclksAndArrivals();
  void invalidateGenclksIfPinTouched(const sta::Pin* pin);
  void invalidateGenclksIfPinOrPropCapTouched(const sta::Pin* pin);
  void invalidateGenclksIfInstTouched(const sta::Instance* inst);
  void invalidateGenclksIfInstOrPropCapTouched(const sta::Instance* inst);
  void invalidateGenclksIfNetTouched(const sta::Net* net);
  bool syncIfTopologyStale() const;
  void ensureTimingUpdated(bool need_requireds) const;
  void runIncrementalUpdateImpl(bool need_requireds);
  bool refreshPinSlewViol(PinId pid);
  void refreshNetDrvViol(NetId nid);
  void savePinSlewForTrial(TrialFrame& frame, PinId pid);
  void refreshDrvSetsIncremental(const std::unordered_set<NetId>& seed_nets,
                                 const std::unordered_set<InstId>& touched_insts,
                                 TrialFrame* record_frame);
  void rebuildDrvViolSets();
  void recomputeGlobalMetrics(MeasuredEndpointPins* measured = nullptr);
  void invalidateEndpointCache();
  void eraseCachedEndpointVertex(sta::Vertex* v);
  void refreshClockNetCache();
  void syncClockNetCacheIfNeeded();
  void readSearchVertexArrivals(sta::Vertex* v, CornerMode mode, float& out_r, float& out_f) const;
  void readSearchVertexRequireds(sta::Vertex* v, CornerMode mode, float& out_r, float& out_f) const;
  PinPathTiming readPinPathTiming(PinId pin, CornerMode mode, const sta::RiseFall* rf) const;
  void propagatePhysicalClocks(bool propagated);
  float readPinSlewDirect(PinId pin, CornerMode mode, RiseFall rf) const;
  bool evaluateTrialLocal(TrialFrame& frame, TimingMetrics& out_metrics);
  bool recomputeVertexCheckEdgeDelays(sta::Vertex* ep_v);
  bool readRegClkQDelay(sta::Vertex* dv, std::array<std::array<float, 2>, 2>& out_d) const;
  bool canUseReadOnlyBaseline() const;
  uint64_t currentSyncedTopoSeq() const {
    return trial_stack_.empty() ? reconciled_topo_seq_ : trial_stack_.back().synced_topo_seq;
  }
  sta::Scene* sceneFor(CornerMode mode) const;
  const sta::SceneSeq& scenesFor(CornerMode mode) const;
  sta::Vertex* pinVertex(PinId pin) const;
  PinId lookupPinId(const sta::Pin* pin) const;
  bool isClockNetEffective(NetId nid) const;
  void detachInternal(bool preserve_owner_slot);
  void clearInternalState();

  DesignView& design_;
  EventBus& bus_;

  OpenStaAttachConfig config_;
  bool attached_ = false;
  bool subscribed_bus_ = false;
  bool published_seq_overrides_ = false;
  bool dual_corner_ = false;
  bool propagated_clock_ = false;
  bool has_generated_clocks_ = false;
  bool genclk_masters_dirty_ = false;
  bool metrics_dirty_ = true;
  bool requireds_dirty_ = true;
  bool drv_sets_dirty_ = true;
  bool rollback_baseline_valid_ = false;
  bool prev_paths_cleared_ = false;
  int ensured_dcalc_max_level_ = -1;
  struct CachedEndpointSlacks {
    sta::Vertex* v = nullptr;
    uint8_t cap_kind = 0;  // 0=reg, 1=icg, 2=io
    float max_slk = opensta_detail::kPosInf;
    float min_slk = opensta_detail::kPosInf;
    float r2r_max = opensta_detail::kPosInf;
    float r2r_min = opensta_detail::kPosInf;
    float icg_max = opensta_detail::kPosInf;
    float icg_min = opensta_detail::kPosInf;
    float io_max = opensta_detail::kPosInf;
    float io_min = opensta_detail::kPosInf;
  };
  bool ep_cache_valid_ = false;
  std::vector<CachedEndpointSlacks> ep_cache_;
  std::unordered_map<sta::Vertex*, size_t> ep_cache_idx_;

  bool split_corner_parasitics_ = false;
  bool had_spef_loaded_ = false;

  Tcl_Interp* interp_ = nullptr;
  std::unique_ptr<IecoSta> sta_;
  sta::ConcreteNetwork* concrete_net_ = nullptr;
  sta::Instance* top_inst_ = nullptr;
  sta::Scene* late_scene_ = nullptr;
  sta::Scene* early_scene_ = nullptr;
  sta::SceneSeq late_scene_seq_;
  sta::SceneSeq early_scene_seq_;
  sta::SceneSeq all_scene_seq_;
  sta::Parasitics* late_parasitics_ = nullptr;
  sta::Parasitics* early_parasitics_ = nullptr;

  float primary_clk_period_s_ = 0.0f;
  float design_max_slew_s_ = opensta_detail::kPosInf;
  float design_max_cap_f_ = opensta_detail::kPosInf;
  float design_max_fanout_ = opensta_detail::kPosInf;
  float override_max_fanout_ = opensta_detail::kPosInf;

  // Master-level caches indexed by DesignView MasterId
  std::vector<MasterCache> master_caches_;

  // Dense DesignView <-> OpenSTA ConcreteNetwork mirrors
  std::vector<sta::Instance*> inst_to_sta_;
  std::vector<MasterId> synced_inst_master_;
  std::vector<std::vector<PinId>> synced_inst_pins_;
  std::vector<sta::Net*> net_to_sta_;
  std::vector<std::vector<PinId>> synced_net_pins_;
  std::vector<sta::Pin*> pin_to_sta_;
  std::vector<NetId> synced_pin_net_;
  std::vector<uint32_t> synced_pin_net_pos_;
  std::vector<std::array<float, 2>> cached_pin_late_slew_;
  std::unordered_map<const sta::Pin*, PinId> sta_pin_to_id_;
  std::unordered_set<PinId> dirty_pins_;

  // Parasitic RC trees managed via setNetRcTree / setNetRcTreeForCorner
  std::vector<std::shared_ptr<const NetRcTree>> rc_trees_[2];
  std::vector<std::shared_ptr<const SavedPiElmoreNet>> pi_elmore_backups_[2];
  std::vector<uint8_t> has_rc_tree_[2];
  std::vector<uint8_t> rc_dirty_[2];

  // A clock push adds to network latency only. Preserve exact pin/clock
  // annotations (including absent edges) for a lossless undo.
  struct OffsetClock {
    sta::Mode* mode;
    sta::Clock* clock;
    bool propagated_pin;
    struct Latency {
      float base = opensta_detail::kPosInf;
      float original = opensta_detail::kPosInf;
    } values[2][2];  // source edge, min/max
  };
  struct ClockOffset {
    float delta_s = 0.0f;
    std::vector<OffsetClock> clocks;
  };
  std::unordered_map<PinId, ClockOffset> clk_latency_offsets_;

  // Incremental dirty tracking & DRV violation caches
  std::unordered_set<InstId> dirty_insts_;
  std::unordered_set<NetId> dirty_nets_;
  std::unordered_set<PinId> slew_viol_pins_;
  std::unordered_set<NetId> cap_viol_nets_;
  std::unordered_set<NetId> fo_viol_nets_;
  TimingMetrics cached_metrics_;
  TimingGroupMetrics cached_group_metrics_;
  float cached_raw_setup_wns_ = opensta_detail::kPosInf;
  float cached_raw_hold_wns_ = opensta_detail::kPosInf;
  uint32_t cached_measured_setup_endpoints_ = 0;
  uint32_t cached_measured_hold_endpoints_ = 0;

  // Cached clock-net bitmap refreshed on attach/sync/clock-mode change for O(1) queries
  std::vector<uint8_t> cached_is_clk_net_;
  uint64_t synced_clk_net_version_ = 0;
  uint64_t reconciled_topo_seq_ = 0;

  // Cached O(1) generated-clock protection index rebuilt after timing/Genclks updates
  // and cleared immediately before any protected graph mutation invalidates entries.
  struct GenclkProtectionCache {
    bool valid = false;
    bool any_propagated_genclk = false;
    std::unordered_set<const sta::Vertex*> vertices;
    std::unordered_set<const sta::Pin*> pins;
    std::unordered_set<const sta::Net*> protected_load_nets;
    std::unordered_set<const sta::Net*> prop_src_nets;
    void clear() {
      valid = false;
      any_propagated_genclk = false;
      vertices.clear();
      pins.clear();
      protected_load_nets.clear();
      prop_src_nets.clear();
    }
  };
  GenclkProtectionCache genclk_cache_;

  // TrialScope stack
  uint64_t next_scope_id_ = 1;
  uint64_t unique_sta_child_seq_ = 1;
  std::unordered_set<const sta::Instance*> sdc_clock_or_annot_insts_;
  std::unordered_set<const sta::Instance*> tombstoned_sta_insts_;
  std::vector<TrialFrame> trial_stack_;
  LocalEvalScratch eval_scratch_;
};

}  // namespace ieco
