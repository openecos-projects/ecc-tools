// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ieco/timing_view.hpp"

namespace ieco {

// DEF may escape terminal names that Liberty stores literally (e.g. DATA\[0\]).
inline std::string unescapePortName(std::string_view name) {
  std::string result;
  result.reserve(name.size());
  for (size_t i = 0; i < name.size(); ++i) {
    if (name[i] == '\\' && i + 1 < name.size()) ++i;
    result.push_back(name[i]);
  }
  return result;
}

/// Pure virtual backend interface isolating TimingView from specific STA engine headers
/// (iSTA vs optional standalone OpenSTA).
class ITimingBackend {
 public:
  virtual ~ITimingBackend() = default;

  virtual TimingBackendKind kind() const = 0;

  // --- Lifecycle ---
  virtual bool attachFromIsta(ista::Database* /*max_db*/, ista::DelayCalculator* /*max_dcalc*/,
                              ista::Database* /*min_db*/, ista::DelayCalculator* /*min_dcalc*/) {
    return false;
  }
  virtual bool attachFromOpenSta(const OpenStaAttachConfig& /*config*/) { return false; }
  virtual bool loadMinCornerLiberty(const std::vector<std::string>& /*min_lib_paths*/) {
    return false;
  }
  virtual bool readSpef(std::string_view /*spef_path*/, CornerMode /*mode*/) { return false; }
  virtual void setThreadCount(int /*thread_count*/) {}
  virtual void detach() = 0;
  virtual bool isAttached() const = 0;
  virtual bool hasDualCorner() const = 0;
  virtual void syncFromAuthoritativeSta() = 0;

  // --- Incremental Updates ---
  virtual void markDirtyNet(NetId net) = 0;
  virtual void markDirtyInst(InstId inst) = 0;
  virtual void updateIncremental() = 0;
  virtual void reconcileReclaimedSlots() {}
  virtual void rebuildAllDrvSets() {}

  // --- TrialScope ---
  virtual uint64_t beginTrialScope(std::span<const InstId> seed_insts) = 0;
  virtual TimingMetrics evaluateTrialScope(uint64_t scope_id) = 0;
  virtual TrialTimingResult evaluateTrialScopeDetailed(uint64_t scope_id,
                                                       TrialAccuracy /*accuracy*/) {
    TrialTimingResult r;
    r.metrics = evaluateTrialScope(scope_id);
    r.actual_accuracy = TrialAccuracy::kLocalProjection;
    r.valid = isAttached();
    return r;
  }
  virtual void commitTrialScope(uint64_t /*scope_id*/) {}
  virtual void endTrialScope(uint64_t scope_id) = 0;

  // --- Pin & Global Timing Queries ---
  virtual TimingMetrics globalMetrics() const = 0;
  virtual TrialTimingResult globalMetricsDetailed() const {
    TrialTimingResult r;
    r.metrics = globalMetrics();
    r.actual_accuracy = TrialAccuracy::kFullIncremental;
    r.valid = isAttached();
    return r;
  }
  virtual TimingGroupMetrics groupMetrics() const { return TimingGroupMetrics{}; }
  virtual float pinArrival(PinId pin, CornerMode mode, RiseFall rf) const = 0;
  virtual float pinRequired(PinId pin, CornerMode mode, RiseFall rf) const = 0;
  virtual float pinSlack(PinId pin, CornerMode mode, RiseFall rf) const = 0;
  virtual float pinWorstSlack(PinId pin, CornerMode mode) const = 0;
  virtual float endpointWorstSlack(PinId pin, CornerMode mode) const { return pinWorstSlack(pin, mode); }
  // Backends with multiple path tags per transition must override this.
  virtual PinPathTiming pinWorstPathTiming(PinId pin, CornerMode mode) const {
    PinPathTiming worst;
    for (RiseFall rf : {RiseFall::kRise, RiseFall::kFall}) {
      const float slack = pinSlack(pin, mode, rf);
      if (slack < worst.slack_s) {
        worst = {pinArrival(pin, mode, rf), pinRequired(pin, mode, rf), slack, rf};
      }
    }
    return worst;
  }
  virtual float pinSlew(PinId pin, CornerMode mode, RiseFall rf) const = 0;
  virtual float pinMaxSlewLimit(PinId pin) const = 0;
  virtual float pinMaxCapLimit(PinId pin) const = 0;
  virtual float pinMaxFanoutLimit(PinId pin) const = 0;
  virtual float pinFanoutLoad(PinId /*pin*/) const { return 1.0f; }
  virtual float pinInputCap(PinId pin, CornerMode mode, RiseFall rf) const = 0;
  virtual float netTotalCap(NetId net, CornerMode mode) const = 0;
  virtual float elmoreDelay(PinId sink_pin, CornerMode mode, RiseFall rf) const = 0;
  virtual std::vector<PathEndSummary> findPathEnds(CornerMode mode, uint32_t max_paths) const = 0;
  virtual std::vector<SetupDataPath> findSetupDataPaths(uint32_t /*max_paths*/,
                                                        bool /*include_non_violating*/) const {
    return {};
  }
  virtual void ensureRequiredsReady() const = 0;
  virtual std::vector<PinId> allEndpointPins() const = 0;
  virtual MeasuredEndpointPins measuredEndpointPins() const { return {}; }
  virtual TaggedSnapshot collectTaggedChecks(std::span<const PinId> /*pins*/,
                                             bool /*include_all_endpoints*/) const {
    TaggedSnapshot snap;
    snap.complete = false;
    snap.unresolved.push_back("backend_unsupported");
    return snap;
  }
  virtual std::vector<TimingFaninArc> pinFaninArcs(PinId pin, CornerMode mode) const = 0;
  virtual uint32_t pinClockDomainId(PinId pin, CornerMode mode) const = 0;
  virtual bool isEndpointPin(PinId pin) const = 0;
  virtual bool isStartpointPin(PinId pin) const = 0;
  virtual bool isClockPin(PinId pin) const = 0;
  virtual bool isClockPin(PinId pin, CornerMode /*mode*/) const { return isClockPin(pin); }
  virtual bool isClockNet(NetId net) const = 0;

  // --- Design / Clock Constraint Queries ---
  virtual float primaryClockPeriod() const = 0;
  virtual float designMaxSlewLimit() const = 0;
  virtual float designMaxCapLimit() const = 0;
  virtual float designMaxFanoutLimit() const = 0;
  virtual void setDesignMaxFanout(float max_fanout) = 0;

  // --- Liberty Equivalence, Power & Cell Modeling Queries ---
  virtual std::vector<MasterId> equivMasters(MasterId master) const = 0;
  virtual uint32_t cmosSeriesStackDepth(MasterId master) const = 0;
  virtual double cellLeakagePowerW(MasterId master) const = 0;
  virtual double masterLibertyArea(MasterId master) const = 0;
  virtual bool isMasterBuffer(MasterId master) const = 0;
  virtual bool isMasterInverter(MasterId master) const = 0;
  virtual bool isMasterSequential(MasterId master) const = 0;
  virtual bool isMasterClockGating(MasterId master) const = 0;
  virtual bool isMasterThreeState(MasterId master) const = 0;
  virtual bool isPinThreeState(PinId /*pin*/) const { return false; }
  virtual bool isMasterMacro(MasterId /*master*/) const { return false; }
  virtual float masterPinCap(MasterId master, std::string_view term_name, CornerMode mode,
                             RiseFall rf) const = 0;
  virtual float masterDriveResistance(MasterId master, CornerMode mode) const = 0;
  virtual float masterMaxCap(MasterId master, std::string_view out_term) const = 0;
  virtual float masterMaxSlew(MasterId master, std::string_view term_name) const = 0;
  virtual std::string masterLibraryName(MasterId master) const = 0;
  virtual CellArcPrediction predictCellArc(MasterId master, std::string_view in_term,
                                           std::string_view out_term, float load_cap_f,
                                           float in_slew_s, CornerMode mode,
                                           RiseFall out_rf) const = 0;
  virtual std::vector<LogicTermToken> masterOutputFunction(MasterId master,
                                                           std::string_view out_term) const = 0;
  virtual std::vector<CellArcNldm> masterNldmArcs(MasterId master, CornerMode mode) const = 0;

  // --- Clock / Useful Skew / Parasitic Hooks ---
  virtual void setPropagatedClock(bool propagated) = 0;
  virtual bool isPropagatedClock() const = 0;
  virtual void setClockLatencyOffset(PinId clk_pin, float delta_s) = 0;
  virtual void setClockLatencyOffsets(std::span<const std::pair<PinId, float>> offsets) {
    for (const auto& [pin, delta_s] : offsets) setClockLatencyOffset(pin, delta_s);
  }
  virtual void clearClockLatencyOffsets() = 0;
  virtual float clockCpprCredit(PinId launch_clk_pin, PinId capture_clk_pin, CornerMode mode,
                                RiseFall rf) const = 0;
  virtual void setNetRcTree(const NetRcTree& tree) = 0;
  virtual void setNetRcTreeForCorner(CornerMode mode, const NetRcTree& tree) = 0;
  virtual void clearNetParasitics(NetId net) = 0;
  virtual std::vector<CellArcNldm> masterNldmArcSets(MasterId master, CornerMode mode) const {
    return masterNldmArcs(master, mode);
  }
  virtual bool hasNetRcTree(NetId net) const = 0;
};

std::unique_ptr<ITimingBackend> createIstaIncBackend(DesignView& design, EventBus& bus);

#if defined(IECO_HAS_OPENSTA) && IECO_HAS_OPENSTA
std::unique_ptr<ITimingBackend> createOpenStaIncBackend(DesignView& design, EventBus& bus);
#endif

}  // namespace ieco
