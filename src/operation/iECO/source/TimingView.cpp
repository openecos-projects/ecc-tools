// SPDX-License-Identifier: MulanPSL-2.0
#include "ieco/timing_view.hpp"

#include "DataManager.hpp"
#include "ieco/design_view.hpp"
#include "timing_backend.hpp"

namespace ieco {

// ============================================================================
// TrialScope RAII
// ============================================================================

TimingView::TrialScope::TrialScope(TimingView& timing, std::span<const InstId> seed_insts)
    : timing_(timing) {
  scope_id_ = timing_.beginTrialScope(seed_insts);
}

TimingView::TrialScope::~TrialScope() {
  if (scope_id_ != 0) {
    timing_.endTrialScope(scope_id_);
  }
}

TimingMetrics TimingView::TrialScope::evaluateTrial() {
  const TimingMetrics m = timing_.evaluateTrialScope(scope_id_);
  last_accuracy_ = timing_.lastTrialScopeAccuracy();
  return m;
}

TrialTimingResult TimingView::TrialScope::evaluateTrialDetailed(TrialAccuracy accuracy) {
  const TrialTimingResult res = timing_.evaluateTrialScopeDetailed(scope_id_, accuracy);
  last_accuracy_ = res.actual_accuracy;
  return res;
}

void TimingView::TrialScope::commit() {
  if (scope_id_ != 0) {
    timing_.commitTrialScope(scope_id_);
  }
}

// ============================================================================
// TimingView Facade
// ============================================================================

TimingView::TimingView(DesignView& design, EventBus& bus)
    : design_(design), bus_(bus), backend_(createIstaIncBackend(design, bus)) {}

TimingView::~TimingView() {
  if (backend_) {
    backend_->detach();
  }
}

bool TimingView::isOpenStaAvailable() {
#if defined(IECO_HAS_OPENSTA) && IECO_HAS_OPENSTA
  return true;
#else
  return false;
#endif
}

TimingBackendKind TimingView::activeBackend() const {
  return backend_ ? backend_->kind() : TimingBackendKind::kIstaInc;
}

bool TimingView::attachFromIsta(ista::Database* max_db, ista::DelayCalculator* max_dcalc,
                                ista::Database* min_db, ista::DelayCalculator* min_dcalc) {
  if (!backend_ || backend_->kind() != TimingBackendKind::kIstaInc) {
    if (backend_) backend_->detach();
    backend_ = createIstaIncBackend(design_, bus_);
  }
  return backend_->attachFromIsta(max_db, max_dcalc, min_db, min_dcalc);
}

bool TimingView::attachFromCurrentIsta() {
  if (!ista::DataManager::isInitialized() || !design_.isAttached()) return false;
  return attachFromIsta(&STADM.getDatabase(), nullptr, nullptr, nullptr);
}

bool TimingView::attachFromOpenSta(const OpenStaAttachConfig& config) {
#if defined(IECO_HAS_OPENSTA) && IECO_HAS_OPENSTA
  if (!design_.isAttached()) return false;
  if (!backend_ || backend_->kind() != TimingBackendKind::kOpenSta) {
    if (backend_) backend_->detach();
    backend_ = createOpenStaIncBackend(design_, bus_);
  }
  return backend_->attachFromOpenSta(config);
#else
  (void)config;
  return false;
#endif
}

bool TimingView::loadMinCornerLiberty(const std::vector<std::string>& min_lib_paths) {
  return backend_ ? backend_->loadMinCornerLiberty(min_lib_paths) : false;
}

bool TimingView::readSpef(std::string_view spef_path, CornerMode mode) {
  return backend_ ? backend_->readSpef(spef_path, mode) : false;
}

void TimingView::setThreadCount(int thread_count) {
  if (backend_) backend_->setThreadCount(thread_count);
}

void TimingView::detach() {
  if (backend_) backend_->detach();
}

bool TimingView::isAttached() const { return backend_ && backend_->isAttached(); }
bool TimingView::hasDualCorner() const { return backend_ && backend_->hasDualCorner(); }

void TimingView::syncFromAuthoritativeSta() {
  if (backend_) backend_->syncFromAuthoritativeSta();
}

void TimingView::markDirtyNet(NetId net) {
  if (backend_) backend_->markDirtyNet(net);
}

void TimingView::markDirtyInst(InstId inst) {
  if (backend_) backend_->markDirtyInst(inst);
}

void TimingView::updateIncremental() {
  if (backend_) backend_->updateIncremental();
}

void TimingView::reconcileReclaimedSlots() {
  if (backend_) backend_->reconcileReclaimedSlots();
}

void TimingView::rebuildAllDrvSets() {
  if (backend_) backend_->rebuildAllDrvSets();
}

uint64_t TimingView::beginTrialScope(std::span<const InstId> seed_insts) {
  return backend_ ? backend_->beginTrialScope(seed_insts) : 0;
}

TimingMetrics TimingView::evaluateTrialScope(uint64_t scope_id) {
  return backend_ ? backend_->evaluateTrialScope(scope_id) : TimingMetrics{};
}

TrialTimingResult TimingView::evaluateTrialScopeDetailed(uint64_t scope_id,
                                                         TrialAccuracy accuracy) {
  return backend_ ? backend_->evaluateTrialScopeDetailed(scope_id, accuracy) : TrialTimingResult{};
}

TrialAccuracy TimingView::lastTrialScopeAccuracy() const {
  return backend_ ? backend_->lastTrialScopeAccuracy() : TrialAccuracy::kLocalProjection;
}

TrialEvalStats TimingView::trialEvalStats() const {
  return backend_ ? backend_->trialEvalStats() : TrialEvalStats{};
}

void TimingView::resetTrialEvalStats() {
  if (backend_) backend_->resetTrialEvalStats();
}

void TimingView::commitTrialScope(uint64_t scope_id) {
  if (backend_) backend_->commitTrialScope(scope_id);
}

void TimingView::endTrialScope(uint64_t scope_id) {
  if (backend_) backend_->endTrialScope(scope_id);
}

TimingMetrics TimingView::globalMetrics() const {
  return backend_ ? backend_->globalMetrics() : TimingMetrics{};
}

TrialTimingResult TimingView::globalMetricsDetailed() const {
  return backend_ ? backend_->globalMetricsDetailed() : TrialTimingResult{};
}

TimingGroupMetrics TimingView::groupMetrics() const {
  return backend_ ? backend_->groupMetrics() : TimingGroupMetrics{};
}

float TimingView::pinArrival(PinId pin, CornerMode mode, RiseFall rf) const {
  return backend_ ? backend_->pinArrival(pin, mode, rf) : -std::numeric_limits<float>::infinity();
}

float TimingView::pinRequired(PinId pin, CornerMode mode, RiseFall rf) const {
  return backend_ ? backend_->pinRequired(pin, mode, rf) : std::numeric_limits<float>::infinity();
}

float TimingView::pinSlack(PinId pin, CornerMode mode, RiseFall rf) const {
  return backend_ ? backend_->pinSlack(pin, mode, rf) : std::numeric_limits<float>::infinity();
}

float TimingView::pinWorstSlack(PinId pin, CornerMode mode) const {
  return backend_ ? backend_->pinWorstSlack(pin, mode) : std::numeric_limits<float>::infinity();
}

PinPathTiming TimingView::pinWorstPathTiming(PinId pin, CornerMode mode) const {
  return backend_ ? backend_->pinWorstPathTiming(pin, mode) : PinPathTiming{};
}

float TimingView::pinSlew(PinId pin, CornerMode mode, RiseFall rf) const {
  return backend_ ? backend_->pinSlew(pin, mode, rf) : 0.0f;
}

float TimingView::pinMaxSlewLimit(PinId pin) const {
  return backend_ ? backend_->pinMaxSlewLimit(pin) : std::numeric_limits<float>::infinity();
}

float TimingView::pinMaxCapLimit(PinId pin) const {
  return backend_ ? backend_->pinMaxCapLimit(pin) : std::numeric_limits<float>::infinity();
}

float TimingView::pinMaxFanoutLimit(PinId pin) const {
  return backend_ ? backend_->pinMaxFanoutLimit(pin) : std::numeric_limits<float>::infinity();
}

float TimingView::pinFanoutLoad(PinId pin) const {
  return backend_ ? backend_->pinFanoutLoad(pin) : 1.0f;
}

float TimingView::pinInputCap(PinId pin, CornerMode mode, RiseFall rf) const {
  return backend_ ? backend_->pinInputCap(pin, mode, rf) : 0.0f;
}

float TimingView::netTotalCap(NetId net, CornerMode mode) const {
  return backend_ ? backend_->netTotalCap(net, mode) : 0.0f;
}

float TimingView::elmoreDelay(PinId sink_pin, CornerMode mode, RiseFall rf) const {
  return backend_ ? backend_->elmoreDelay(sink_pin, mode, rf) : 0.0f;
}

std::vector<PathEndSummary> TimingView::findPathEnds(CornerMode mode, uint32_t max_paths) const {
  return backend_ ? backend_->findPathEnds(mode, max_paths) : std::vector<PathEndSummary>{};
}

std::vector<SetupDataPath> TimingView::findSetupDataPaths(uint32_t max_paths,
                                                          bool include_non_violating) const {
  return backend_ ? backend_->findSetupDataPaths(max_paths, include_non_violating)
                  : std::vector<SetupDataPath>{};
}

void TimingView::ensureRequiredsReady() const {
  if (backend_) backend_->ensureRequiredsReady();
}

MeasuredEndpointPins TimingView::measuredEndpointPins() const {
  return backend_ ? backend_->measuredEndpointPins() : MeasuredEndpointPins{};
}

TaggedSnapshot TimingView::collectTaggedChecks(std::span<const PinId> pins,
                                               bool include_all_endpoints) const {
  if (!backend_) {
    TaggedSnapshot snap;
    snap.complete = false;
    snap.unresolved.push_back("timing_not_attached");
    return snap;
  }
  return backend_->collectTaggedChecks(pins, include_all_endpoints);
}

std::vector<PinId> TimingView::allEndpointPins() const {
  return backend_ ? backend_->allEndpointPins() : std::vector<PinId>{};
}

std::vector<TimingFaninArc> TimingView::pinFaninArcs(PinId pin, CornerMode mode) const {
  return backend_ ? backend_->pinFaninArcs(pin, mode) : std::vector<TimingFaninArc>{};
}

uint32_t TimingView::pinClockDomainId(PinId pin, CornerMode mode) const {
  return backend_ ? backend_->pinClockDomainId(pin, mode) : 0u;
}

bool TimingView::isEndpointPin(PinId pin) const {
  return backend_ && backend_->isEndpointPin(pin);
}

bool TimingView::isStartpointPin(PinId pin) const {
  return backend_ && backend_->isStartpointPin(pin);
}

bool TimingView::isClockPin(PinId pin) const { return backend_ && backend_->isClockPin(pin); }
bool TimingView::isClockNet(NetId net) const { return backend_ && backend_->isClockNet(net); }

float TimingView::primaryClockPeriod() const {
  return backend_ ? backend_->primaryClockPeriod() : 0.0f;
}

float TimingView::designMaxSlewLimit() const {
  return backend_ ? backend_->designMaxSlewLimit() : std::numeric_limits<float>::infinity();
}

float TimingView::designMaxCapLimit() const {
  return backend_ ? backend_->designMaxCapLimit() : std::numeric_limits<float>::infinity();
}

float TimingView::designMaxFanoutLimit() const {
  return backend_ ? backend_->designMaxFanoutLimit() : std::numeric_limits<float>::infinity();
}

void TimingView::setDesignMaxFanout(float max_fanout) {
  if (backend_) backend_->setDesignMaxFanout(max_fanout);
}

std::vector<MasterId> TimingView::equivMasters(MasterId master) const {
  return backend_ ? backend_->equivMasters(master) : std::vector<MasterId>{};
}

uint32_t TimingView::cmosSeriesStackDepth(MasterId master) const {
  return backend_ ? backend_->cmosSeriesStackDepth(master) : 1u;
}

double TimingView::cellLeakagePowerW(MasterId master) const {
  return backend_ ? backend_->cellLeakagePowerW(master) : 0.0;
}

double TimingView::masterLibertyArea(MasterId master) const {
  return backend_ ? backend_->masterLibertyArea(master) : 0.0;
}

bool TimingView::isMasterBuffer(MasterId master) const {
  return backend_ && backend_->isMasterBuffer(master);
}

bool TimingView::isMasterInverter(MasterId master) const {
  return backend_ && backend_->isMasterInverter(master);
}

bool TimingView::isMasterSequential(MasterId master) const {
  return backend_ && backend_->isMasterSequential(master);
}

bool TimingView::isMasterClockGating(MasterId master) const {
  return backend_ && backend_->isMasterClockGating(master);
}

bool TimingView::isMasterThreeState(MasterId master) const {
  return backend_ && backend_->isMasterThreeState(master);
}

float TimingView::masterPinCap(MasterId master, std::string_view term_name, CornerMode mode,
                               RiseFall rf) const {
  return backend_ ? backend_->masterPinCap(master, term_name, mode, rf) : 0.0f;
}

float TimingView::masterDriveResistance(MasterId master, CornerMode mode) const {
  return backend_ ? backend_->masterDriveResistance(master, mode) : 0.0f;
}

float TimingView::masterMaxCap(MasterId master, std::string_view out_term) const {
  return backend_ ? backend_->masterMaxCap(master, out_term)
                  : std::numeric_limits<float>::infinity();
}

float TimingView::masterMaxSlew(MasterId master, std::string_view term_name) const {
  return backend_ ? backend_->masterMaxSlew(master, term_name)
                  : std::numeric_limits<float>::infinity();
}

std::string TimingView::masterLibraryName(MasterId master) const {
  return backend_ ? backend_->masterLibraryName(master) : std::string{};
}

CellArcPrediction TimingView::predictCellArc(MasterId master, std::string_view in_term,
                                             std::string_view out_term, float load_cap_f,
                                             float in_slew_s, CornerMode mode,
                                             RiseFall out_rf) const {
  return backend_ ? backend_->predictCellArc(master, in_term, out_term, load_cap_f, in_slew_s, mode,
                                             out_rf)
                  : CellArcPrediction{};
}

std::vector<LogicTermToken> TimingView::masterOutputFunction(MasterId master,
                                                             std::string_view out_term) const {
  return backend_ ? backend_->masterOutputFunction(master, out_term)
                  : std::vector<LogicTermToken>{};
}

std::vector<CellArcNldm> TimingView::masterNldmArcs(MasterId master, CornerMode mode) const {
  return backend_ ? backend_->masterNldmArcs(master, mode) : std::vector<CellArcNldm>{};
}

std::vector<CellArcNldm> TimingView::masterNldmArcSets(MasterId master, CornerMode mode) const {
  return backend_ ? backend_->masterNldmArcSets(master, mode) : std::vector<CellArcNldm>{};
}

void TimingView::setPropagatedClock(bool propagated) {
  if (backend_) backend_->setPropagatedClock(propagated);
}

bool TimingView::isPropagatedClock() const {
  return backend_ && backend_->isPropagatedClock();
}

void TimingView::setClockLatencyOffset(PinId clk_pin, float delta_s) {
  if (backend_) backend_->setClockLatencyOffset(clk_pin, delta_s);
}

void TimingView::setClockLatencyOffsets(std::span<const std::pair<PinId, float>> offsets) {
  if (backend_) backend_->setClockLatencyOffsets(offsets);
}

void TimingView::clearClockLatencyOffsets() {
  if (backend_) backend_->clearClockLatencyOffsets();
}

float TimingView::clockCpprCredit(PinId launch_clk_pin, PinId capture_clk_pin, CornerMode mode,
                                  RiseFall rf) const {
  return backend_ ? backend_->clockCpprCredit(launch_clk_pin, capture_clk_pin, mode, rf) : 0.0f;
}

void TimingView::setNetRcTree(const NetRcTree& tree) {
  if (backend_) backend_->setNetRcTree(tree);
}

void TimingView::setNetRcTreeForCorner(CornerMode mode, const NetRcTree& tree) {
  if (backend_) backend_->setNetRcTreeForCorner(mode, tree);
}

void TimingView::clearNetParasitics(NetId net) {
  if (backend_) backend_->clearNetParasitics(net);
}

bool TimingView::hasNetRcTree(NetId net) const {
  return backend_ && backend_->hasNetRcTree(net);
}

}  // namespace ieco
