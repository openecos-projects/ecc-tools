// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ieco/types.hpp"

namespace ista {
class Database;
class DelayCalculator;
}  // namespace ista

namespace ieco {

class DesignView;
class EventBus;
class ITimingBackend;

enum class TimingBackendKind : uint8_t {
  kIstaInc = 0,
  kOpenSta = 1,
};

struct OpenStaAttachConfig {
  std::vector<std::string> max_lib_paths;  // Late/setup corner Liberty files (or single-corner)
  std::vector<std::string> min_lib_paths;  // Optional early/hold corner Liberty files
  std::string sdc_path;                    // SDC constraint file
  std::string spef_path;                   // Optional initial SPEF (late/shared)
  std::string min_spef_path;               // Optional early/min SPEF
  std::string top_module_name;             // Optional override (defaults to DesignView::designName())
  std::string delay_calc = "dmp_ceff_elmore";
  int thread_count = 0;                    // 0 = auto
  bool crpr_enabled = true;
  bool propagate_all_clocks = false;
  // Optional independent hold constraints. Requires min_lib_paths. An empty
  // path keeps the shared SDC contract for existing single-mode callers.
  std::string min_sdc_path;
  // Optional link libraries for matching an external MCMM link order.
  // The setup/hold libraries still own delay, slew and pin capacitance.
  std::vector<std::string> link_lib_paths;
};

/// Times of a single worst-slack path through a pin, in seconds. A positive
/// infinite slack means no constrained path. pinArrival() and pinRequired()
/// are independent extrema and need not identify this same path.
struct PinPathTiming {
  float arrival_s = -std::numeric_limits<float>::infinity();
  float required_s = std::numeric_limits<float>::infinity();
  float slack_s = std::numeric_limits<float>::infinity();
  RiseFall transition = RiseFall::kRise;
};

struct TimingMetrics {
  float setup_wns = 0.0f;
  float setup_tns = 0.0f;
  float hold_wns = 0.0f;
  float hold_tns = 0.0f;
  uint32_t slew_violations = 0;
  uint32_t cap_violations = 0;
  uint32_t fanout_violations = 0;
};

enum class TrialAccuracy : uint8_t {
  kLocalProjection = 0,
  kFullIncremental = 1,
};

// Sorted, measured endpoint identities for structural comparisons. A pin
// contributes only when a constrained path end has a finite slack in that scene.
struct MeasuredEndpointPins {
  std::vector<PinId> setup;
  std::vector<PinId> hold;
};

// Per-check coverage & tagged timing export: distinguishes finite
// constrained checks, proven-inactive checks, and unknown/missing coverage.
enum class CheckCoverage : uint8_t {
  kFinite = 0,
  kProvenInactive = 1,
  kUnknown = 2,
};

struct TaggedCheck {
  PinId pin = kInvalidId;
  CornerMode corner = CornerMode::kLate;
  RiseFall data_rf = RiseFall::kRise;
  std::string scene;
  std::string mode;
  std::string role;          // e.g. "setup", "hold", "recovery", "removal", "output_delay"
  std::string group;         // e.g. "reg2reg:<launch>-><capture>", "reg2icg:...", "in2reg:...", "reg2out:...", "in2out:...", "in2icg:..."
  std::string launch_clock;
  std::string capture_clock;
  std::string edge_pair;     // e.g. "r->r", "r->f", "f->r", "f->f"
  std::string exception_key; // e.g. "mcp", "path_delay", ""
  CheckCoverage coverage = CheckCoverage::kUnknown;
  double arrival_s = 0.0;
  double required_s = 0.0;
  double slack_s = 0.0;
  double period_s = 0.0;
};

struct TaggedSnapshot {
  bool complete = false;
  bool has_early = false;
  bool has_late = false;
  std::vector<TaggedCheck> entries;
  std::vector<std::string> unresolved;
};

struct GroupTimingSummary {
  float raw_setup_wns = std::numeric_limits<float>::infinity();
  float setup_tns = 0.0f;
  uint32_t setup_violating_endpoints = 0;
  uint32_t measured_setup_endpoints = 0;
  float raw_hold_wns = std::numeric_limits<float>::infinity();
  float hold_tns = 0.0f;
  uint32_t hold_violating_endpoints = 0;
  uint32_t measured_hold_endpoints = 0;
};

struct TimingGroupMetrics {
  GroupTimingSummary reg2reg;
  GroupTimingSummary reg2icg;
  GroupTimingSummary io;
  bool valid = false;
};

struct TrialTimingResult {
  TimingMetrics metrics;
  TrialAccuracy actual_accuracy = TrialAccuracy::kLocalProjection;
  bool complete_requireds = false;
  bool complete_drv = false;
  bool valid = false;
  float raw_setup_wns = std::numeric_limits<float>::infinity();
  float raw_hold_wns = std::numeric_limits<float>::infinity();
  float raw_reg2reg_setup_wns = std::numeric_limits<float>::infinity();
  float raw_reg2reg_setup_tns = 0.0f;
  float raw_reg2icg_setup_wns = std::numeric_limits<float>::infinity();
  float raw_reg2icg_setup_tns = 0.0f;
  uint32_t measured_setup_endpoints = 0;
  uint32_t measured_hold_endpoints = 0;
};

struct TrialEvalStats {
  uint64_t local_trials = 0;          ///< Requested local, stayed in kLocalProjection
  uint64_t explicit_full_trials = 0;  ///< Caller explicitly requested kFullIncremental
  uint64_t fallback_full_trials = 0;  ///< Requested local, backend fell back to kFullIncremental
  uint64_t full_sync_updates = 0;     ///< Authoritative incremental timing updates
  uint64_t begin_scope_syncs = 0;     ///< Baseline syncs triggered inside beginTrialScope()
  uint64_t drv_full_rebuilds = 0;     ///< Full-chip DRV violation-set rebuilds
  uint64_t dcalc_level_resizes = 0;   ///< Full-level delay-calc resizes in local trial/rollback
  uint64_t fb_baseline = 0;           ///< Fallback: baseline/levelize/prior-requires_full
  uint64_t fb_clock = 0;              ///< Fallback: propagated/generated clock or dual-SDC mismatch
  uint64_t fb_check_edge = 0;         ///< Fallback: endpoint check-edge recompute failure
  uint64_t fb_seq_macro = 0;          ///< Fallback: latch/macro/special role or seq launch
  uint64_t fb_cycle_exc = 0;          ///< Fallback: cycle, >24 tag keys, or -through exception
  uint64_t fb_bias = 0;               ///< Fallback: non-finite slack or |bias| > threshold
  uint64_t fb_new_exit = 0;           ///< Fallback: new structural vertex exited local_verts
  uint64_t fb_seq_hold = 0;           ///< Fallback: seq launch early delta hold guard
};

struct DataPathArc {
  PinId from = kInvalidId;
  PinId to = kInvalidId;
  RiseFall from_rf = RiseFall::kRise;
  RiseFall to_rf = RiseFall::kRise;
  double derated_delay_s = 0.0;
  bool is_wire = false;
  bool is_clock_to_q = false;
  uint32_t liberty_arc_id = 0;
};

struct SetupDataPath {
  PinId launch_data_pin = kInvalidId;
  PinId capture_data_pin = kInvalidId;
  uint32_t launch_clock_id = 0;
  uint32_t capture_clock_id = 0;
  uint32_t scene_id = 0;
  double slack_s = 0.0;
  double data_arrival_s = 0.0;
  double data_required_s = 0.0;
  std::vector<DataPathArc> arcs;
  bool is_synchronous = false;
  bool is_setup_data_check = false;
  bool cross_clock_domain = false;
};

struct NetRcSegment {
  uint32_t u = 0;
  uint32_t v = 0;
  double resistance_ohm = 0.0;
  double capacitance_f = 0.0;
};

struct NetRcTree {
  NetId net = kInvalidId;
  std::vector<PinId> node_pins;  // kInvalidId for internal Steiner/GR nodes
  std::vector<double> node_cap_f;
  std::vector<NetRcSegment> segments;
};

struct PathEndSummary {
  PinId endpoint_pin = kInvalidId;
  CornerMode mode = CornerMode::kLate;
  RiseFall rf = RiseFall::kRise;
  float arrival_s = 0.0f;
  float required_s = 0.0f;
  float slack_s = 0.0f;
  std::vector<PinId> path_pins;
};

struct TimingFaninArc {
  PinId from_pin = kInvalidId;
  float delay_s = 0.0f;
  bool is_wire = false;
  bool is_combinational = false;
};

struct CellArcPrediction {
  float delay_s = std::numeric_limits<float>::infinity();
  float slew_s = std::numeric_limits<float>::infinity();
  bool valid = false;
};

struct NldmSurface {
  std::vector<float> slew_axis_ps;  // index_1: input transition in ps
  std::vector<float> cap_axis_pf;   // index_2: output capacitance in pF
  std::vector<float> values_ps;     // row-major [slew_idx * cap_axis_pf.size() + cap_idx] in ps
};

struct CellArcNldm {
  std::string in_term;
  std::string out_term;
  int sense = 0;  // +1 positive_unate, -1 negative_unate, 0 non_unate
  NldmSurface cell_rise;
  NldmSurface cell_fall;
  NldmSurface rise_trans;
  NldmSurface fall_trans;
};

struct LogicTermToken {
  enum class Op : uint8_t {
    kNone = 0,
    kPort,
    kOne,
    kZero,
    kNot,
    kOr,
    kAnd,
    kXor,
  };
  Op op = Op::kNone;
  std::string port_name;
};

struct LayerRcEntry {
  double res_ohm_per_m = 0.0;
  double cap_f_per_m = 0.0;
  double via_res_ohm = 0.0;
};

/// Public facade over iECO's pluggable incremental STA backends (ista_inc / optional OpenSTA).
class TimingView {
 public:
  TimingView(DesignView& design, EventBus& bus);
  ~TimingView();

  TimingView(const TimingView&) = delete;
  TimingView& operator=(const TimingView&) = delete;

  /// Returns true if iECO was compiled with the optional OpenSTA backend (-DIECO_ENABLE_OPENSTA=ON).
  static bool isOpenStaAvailable();

  /// Active timing backend currently owned by this TimingView.
  TimingBackendKind activeBackend() const;

  // --- Lifecycle ---
  bool attachFromIsta(ista::Database* max_db, ista::DelayCalculator* max_dcalc,
                      ista::Database* min_db = nullptr,
                      ista::DelayCalculator* min_dcalc = nullptr);
  bool attachFromCurrentIsta();
  /// Attach using standalone OpenSTA directly over DesignView (requires -DIECO_ENABLE_OPENSTA=ON).
  bool attachFromOpenSta(const OpenStaAttachConfig& config);
  /// Load separate min-corner Liberty files for dual-corner Hold closure alongside max_db.
  bool loadMinCornerLiberty(const std::vector<std::string>& min_lib_paths);
  /// Load a SPEF parasitic file into the active backend (supported natively by OpenSTA).
  bool readSpef(std::string_view spef_path, CornerMode mode = CornerMode::kLate);
  /// Configure worker thread count for multi-threaded STA backends.
  void setThreadCount(int thread_count);
  void detach();
  bool isAttached() const;
  bool hasDualCorner() const;

  /// Pull authoritative stage-boundary RAT, clock latencies, and electrical limits from iSTA.
  void syncFromAuthoritativeSta();

  // --- Incremental Updates ---
  void markDirtyNet(NetId net);
  void markDirtyInst(InstId inst);
  void updateIncremental();
  /// Synchronize restored DesignView deltas, purge dead backend tail mappings, and trim
  /// reclaimed trailing instance/net/pin slots after an outer EcoTransaction rollback (P0-C).
  void reconcileReclaimedSlots();
  /// Force complete full-chip DRV violation-set reconstruction (slew/cap/fanout) (P0-C/D).
  void rebuildAllDrvSets();

  /// 2-hop FrozenConeBoundary sandbox (< 0.4 ms speculative trial) with optional
  /// authoritative reversible full-incremental evaluation (TrialAccuracy::kFullIncremental).
  class TrialScope {
   public:
    TrialScope(TimingView& timing, std::span<const InstId> seed_insts);
    ~TrialScope();
    TrialScope(const TrialScope&) = delete;
    TrialScope& operator=(const TrialScope&) = delete;

    TimingMetrics evaluateTrial();
    TrialTimingResult evaluateTrialDetailed(
        TrialAccuracy accuracy = TrialAccuracy::kLocalProjection);
    TrialAccuracy lastActualAccuracy() const { return last_accuracy_; }
    /// Explicitly mark this TrialScope as committed so endTrialScope preserves
    /// trial-only parasitic/timing updates even without an accompanying DesignView diff.
    void commit();

   private:
    TimingView& timing_;
    uint64_t scope_id_ = 0;
    TrialAccuracy last_accuracy_ = TrialAccuracy::kLocalProjection;
  };

  TrialEvalStats trialEvalStats() const;
  void resetTrialEvalStats();

  // --- Pin & Global Timing Queries (SI seconds / Farads / Ohms) ---
  TimingMetrics globalMetrics() const;
  TrialTimingResult globalMetricsDetailed() const;
  /// Unclamped per-path-group (reg2reg, reg2icg, io) WNS/TNS summary without global masking.
  TimingGroupMetrics groupMetrics() const;
  float pinArrival(PinId pin, CornerMode mode, RiseFall rf) const;
  float pinRequired(PinId pin, CornerMode mode, RiseFall rf) const;
  float pinSlack(PinId pin, CornerMode mode, RiseFall rf) const;
  float pinWorstSlack(PinId pin, CornerMode mode) const;
  PinPathTiming pinWorstPathTiming(PinId pin, CornerMode mode) const;
  float pinSlew(PinId pin, CornerMode mode, RiseFall rf) const;
  float pinMaxSlewLimit(PinId pin) const;
  float pinMaxCapLimit(PinId pin) const;
  float pinMaxFanoutLimit(PinId pin) const;
  /// Liberty fanout_load weight of an input pin (defaults to 1.0 when unspecified).
  float pinFanoutLoad(PinId pin) const;
  float pinInputCap(PinId pin, CornerMode mode = CornerMode::kLate,
                    RiseFall rf = RiseFall::kRise) const;
  float netTotalCap(NetId net, CornerMode mode = CornerMode::kLate) const;
  float elmoreDelay(PinId sink_pin, CornerMode mode, RiseFall rf) const;
  std::vector<PathEndSummary> findPathEnds(CornerMode mode, uint32_t max_paths = 50) const;
  /// Strictly filtered synchronous setup data paths with transition-specific ordered arcs.
  std::vector<SetupDataPath> findSetupDataPaths(uint32_t max_paths = 50,
                                                bool include_non_violating = false) const;
  /// Ensure required times are materialized so subsequent pin slack/arc queries hit read-only cache.
  void ensureRequiredsReady() const;
  /// All alive STA timing endpoints (capture FFs, primary outputs, check pins).
  std::vector<PinId> allEndpointPins() const;
  /// Empty for backends without exact path-end membership or in local projections.
  MeasuredEndpointPins measuredEndpointPins() const;
  /// Read-only tagged per-check export across requested pins and/or all endpoints.
  /// Non-supporting backends return complete=false (fail-closed).
  TaggedSnapshot collectTaggedChecks(std::span<const PinId> pins,
                                     bool include_all_endpoints = false) const;
  /// Timing-role-filtered fanin arcs into `pin` (excludes timing checks; isolates multi-output arcs).
  std::vector<TimingFaninArc> pinFaninArcs(PinId pin, CornerMode mode = CornerMode::kLate) const;
  /// Stable clock-domain ID for the worst-slack path at `pin` (0 if unconstrained/unknown).
  uint32_t pinClockDomainId(PinId pin, CornerMode mode = CornerMode::kLate) const;
  bool isEndpointPin(PinId pin) const;
  bool isStartpointPin(PinId pin) const;
  bool isClockPin(PinId pin) const;
  /// True if net is on an active SDC clock tree (DEF USE CLOCK or propagated from create_clock).
  bool isClockNet(NetId net) const;

  // --- Design / Clock Constraint Queries ---
  float primaryClockPeriod() const;
  float designMaxSlewLimit() const;
  float designMaxCapLimit() const;
  float designMaxFanoutLimit() const;
  void setDesignMaxFanout(float max_fanout);

  // --- Liberty Equivalence, Power & Cell Modeling Queries ---
  std::vector<MasterId> equivMasters(MasterId master) const;
  uint32_t cmosSeriesStackDepth(MasterId master) const;
  double cellLeakagePowerW(MasterId master) const;
  double masterLibertyArea(MasterId master) const;
  bool isMasterBuffer(MasterId master) const;
  bool isMasterInverter(MasterId master) const;
  bool isMasterSequential(MasterId master) const;
  bool isMasterClockGating(MasterId master) const;
  bool isMasterThreeState(MasterId master) const;
  float masterPinCap(MasterId master, std::string_view term_name,
                     CornerMode mode = CornerMode::kLate,
                     RiseFall rf = RiseFall::kRise) const;
  float masterDriveResistance(MasterId master, CornerMode mode = CornerMode::kLate) const;
  float masterMaxCap(MasterId master, std::string_view out_term = {}) const;
  float masterMaxSlew(MasterId master, std::string_view term_name = {}) const;
  std::string masterLibraryName(MasterId master) const;
  CellArcPrediction predictCellArc(MasterId master, std::string_view in_term,
                                   std::string_view out_term, float load_cap_f,
                                   float in_slew_s, CornerMode mode = CornerMode::kLate,
                                   RiseFall out_rf = RiseFall::kRise) const;
  /// RPN token stream of output pin Boolean function (for standalone ABC Liberty builder).
  std::vector<LogicTermToken> masterOutputFunction(MasterId master,
                                                   std::string_view out_term) const;
  /// Exact 2D NLDM lookup tables per (in_term, out_term) arc (for native ABC SC_Lib construction).
  std::vector<CellArcNldm> masterNldmArcs(MasterId master,
                                          CornerMode mode = CornerMode::kLate) const;

  /// One NLDM entry per combinational arc set (including conditional alternatives).
  /// A caller without a known input state must consider all alternatives for each pin pair.
  std::vector<CellArcNldm> masterNldmArcSets(MasterId master,
                                             CornerMode mode = CornerMode::kLate) const;

  // --- Clock / Useful Skew / Parasitic Hooks ---
  void setPropagatedClock(bool propagated);
  bool isPropagatedClock() const;
  void setClockLatencyOffset(PinId clk_pin, float delta_s);
  void setClockLatencyOffsets(std::span<const std::pair<PinId, float>> offsets);
  void clearClockLatencyOffsets();
  float clockCpprCredit(PinId launch_clk_pin, PinId capture_clk_pin, CornerMode mode,
                        RiseFall rf = RiseFall::kRise) const;
  void setNetRcTree(const NetRcTree& tree);
  void setNetRcTreeForCorner(CornerMode mode, const NetRcTree& tree);
  void clearNetParasitics(NetId net);
  bool hasNetRcTree(NetId net) const;

  // Internal TrialScope hooks
  uint64_t beginTrialScope(std::span<const InstId> seed_insts);
  TimingMetrics evaluateTrialScope(uint64_t scope_id);
  TrialTimingResult evaluateTrialScopeDetailed(
      uint64_t scope_id, TrialAccuracy accuracy = TrialAccuracy::kLocalProjection);
  TrialAccuracy lastTrialScopeAccuracy() const;
  void commitTrialScope(uint64_t scope_id);
  void endTrialScope(uint64_t scope_id);

 private:
  DesignView& design_;
  EventBus& bus_;
  std::unique_ptr<ITimingBackend> backend_;
};

}  // namespace ieco
